#include "ui/ReportDialog.h"

#include "painter/PainterTheme.h"
#include "ui/ContentRules.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QClipboard>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QGuiApplication>
#include <QLabel>
#include <QPushButton>
#include <QRadioButton>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

struct Reason { const char *shown; const char *mail; };
constexpr Reason kReasons[] = {
    { QT_TRANSLATE_NOOP("ReportDialog", "Spam or a scam"),                  "Spam or a scam" },
    { QT_TRANSLATE_NOOP("ReportDialog", "Insults, threats or hate"),        "Insults, threats or hate" },
    { QT_TRANSLATE_NOOP("ReportDialog", "Harm to a child"),                 "Harm to a child" },
    { QT_TRANSLATE_NOOP("ReportDialog", "Something else that is illegal or harmful"),
      "Something else that is illegal or harmful" },
};

constexpr int kTextWidth = 400;

} // namespace

ReportDialog::ReportDialog(const talq::ReportedMessage &message, const PainterTheme &theme, QWidget *parent)
    : QDialog(parent)
    , m_message(message)
{
    setWindowTitle(message.aiSummary ? tr("Report a summary") : tr("Report a message"));
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(24, 22, 24, 16);
    root->setSpacing(10);

    const auto addText = [&](const QString &text) {
        auto *l = new QLabel(this);
        // Plain before the text goes in: it holds a name somebody chose, and a name with an
        // <img> in it would otherwise be loaded, from wherever it points, while being measured.
        l->setTextFormat(Qt::PlainText);
        l->setText(text);
        l->setWordWrap(true);
        l->setFixedWidth(kTextWidth);
        // A label guesses its height at another width; at this one it is known.
        l->setMinimumHeight(l->heightForWidth(kTextWidth));
        root->addWidget(l);
        return l;
    };

    addText(message.aiSummary ? tr("What is wrong with this summary?")
            : message.author.isEmpty() ? tr("What is wrong with this message?")
                                     : tr("What is wrong with this message from %1?").arg(message.author));

    m_reasons = new QButtonGroup(this);
    int id = 0;
    for (const Reason &r : kReasons) {
        auto *b = new QRadioButton(tr(r.shown), this);
        m_reasons->addButton(b, id++);
        root->addWidget(b);
    }

    m_withText = new QCheckBox(message.aiSummary ? tr("Include what the summary says")
                                                 : tr("Include what the message says"), this);
    m_withText->setChecked(true);
    m_withText->setVisible(!message.text.isEmpty() || !message.fileName.isEmpty());
    root->addSpacing(4);
    root->addWidget(m_withText);
    root->addSpacing(4);

    QLabel *about = addText(tr("This writes an e-mail to the developer of TalQ in your own mail program. You can read "
                               "and change it, and nothing is sent until you send it."));
    about->setProperty("role", "secondary");
    QLabel *owner = addText(message.aiSummary
        ? tr("The AI runs on your organisation's server, so also tell your administrator: they choose it and can "
             "turn it off.")
        : tr("The chat itself is on your organisation's server, so also tell a moderator or your "
                               "administrator: they can remove the message."));
    owner->setProperty("role", "secondary");

    auto *rules = new QLabel(QStringLiteral("<a href=\"#\" style=\"color:%1;text-decoration:none;\">%2</a>")
                                 .arg(theme.accent.name(), tr("Read the content rules").toHtmlEscaped()),
                             this);
    rules->setTextInteractionFlags(Qt::TextBrowserInteraction);
    connect(rules, &QLabel::linkActivated, this, [this]() { talq::showContentRules(this); });
    root->addWidget(rules, 0, Qt::AlignLeft);

    m_note = addText(QString());
    m_note->hide();

    auto *buttons = new QDialogButtonBox(this);
    m_copy = buttons->addButton(tr("Copy the report"), QDialogButtonBox::ActionRole);
    m_copy->setProperty("variant", "default");
    auto *mail = buttons->addButton(tr("Write the e-mail"), QDialogButtonBox::ActionRole);
    mail->setProperty("variant", "primary");
    buttons->addButton(QDialogButtonBox::Cancel);
    root->addSpacing(6);
    root->addWidget(buttons);

    // A report says why, so both wait for a reason.
    m_copy->setEnabled(false);
    mail->setEnabled(false);
    connect(m_reasons, &QButtonGroup::idClicked, this, [this, mail](int) {
        m_copy->setEnabled(true);
        mail->setEnabled(true);
    });
    connect(m_copy, &QPushButton::clicked, this, &ReportDialog::copyReport);
    connect(mail, &QPushButton::clicked, this, &ReportDialog::openMail);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

QString ReportDialog::reason() const
{
    const int id = m_reasons->checkedId();
    return id < 0 ? QString() : QString::fromLatin1(kReasons[id].mail);
}

talq::ReportedMessage ReportDialog::chosen() const
{
    talq::ReportedMessage m = m_message;
    if (!m_withText->isChecked()) {
        m.text.clear();
        m.fileName.clear();
    }
    return m;
}

void ReportDialog::openMail()
{
    const QByteArray link = talq::reportMailLink(reason(), chosen());
#ifdef Q_OS_WIN
    // Windows itself, not QDesktopServices: Qt looks for a classic mail program only and
    // gives up on the mail app from the Store or a browser set to write mail.
    const std::wstring url = QString::fromLatin1(link).toStdWString();
    const bool opened = reinterpret_cast<INT_PTR>(
        ShellExecuteW(reinterpret_cast<HWND>(winId()), L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
#else
    const bool opened = QDesktopServices::openUrl(QUrl::fromEncoded(link));
#endif
    if (opened) {
        accept();
        return;
    }
    m_note->setText(tr("No mail program opened. Copy the report and send it to %1.")
                        .arg(QString::fromLatin1(talq::kReportAddress)));
    m_note->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_note->setMinimumHeight(m_note->heightForWidth(kTextWidth));
    m_note->show();
    adjustSize();
}

void ReportDialog::copyReport()
{
    if (QClipboard *cb = QGuiApplication::clipboard())
        cb->setText(QStringLiteral("%1\n%2\n\n%3").arg(QString::fromLatin1(talq::kReportAddress),
                                                      talq::reportSubject(),
                                                      talq::reportBody(reason(), chosen())));
    m_copy->setText(tr("Copied"));
    QTimer::singleShot(1500, m_copy, [b = m_copy]() { b->setText(tr("Copy the report")); });
}
