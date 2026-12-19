#include "ui/ContentRules.h"

#include "ui/ReportMail.h"

#include <QCoreApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QVBoxLayout>

namespace talq {

void showContentRules(QWidget *parent)
{
    const auto tr = [](const char *s) { return QCoreApplication::translate("ContentRules", s); };
    QDialog d(parent);
    d.setWindowTitle(tr("Content rules"));
    auto *root = new QVBoxLayout(&d);
    root->setContentsMargins(24, 22, 24, 16);
    root->setSpacing(12);

    const QString li = QStringLiteral("<li style=\"margin-bottom:6px;\">%1</li>");
    const QString html =
        QStringLiteral("<p>%1</p><ul style=\"margin-left:-18px;\">").arg(tr("Do not use TalQ to send:"))
        + li.arg(tr("threats, harassment, or hate against people for who they are"))
        + li.arg(tr("anything that sexualises or harms children"))
        + li.arg(tr("sexual pictures of somebody without their consent"))
        + li.arg(tr("spam, scams, or harmful software"))
        + li.arg(tr("anything else that is against the law"))
        + QStringLiteral("</ul><p>%1</p><p>%2</p>")
              .arg(tr("To report a message, right-click it and choose Report. It writes an e-mail to the developer of "
                      "TalQ, %1, who reads every report.").arg(QString::fromLatin1(kReportAddress)),
                   tr("Chats are kept on the Nextcloud server you signed in to, not by TalQ. The people who run that "
                      "server can remove messages and accounts, and may have rules of their own."));
    auto *text = new QLabel(html, &d);
    text->setTextFormat(Qt::RichText);
    text->setWordWrap(true);
    text->setFixedWidth(420);
    text->setMinimumHeight(text->heightForWidth(420));
    text->setTextInteractionFlags(Qt::TextSelectableByMouse);
    root->addWidget(text);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &d);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    root->addWidget(buttons);
    d.exec();
}

} // namespace talq
