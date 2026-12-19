#pragma once

// The e-mail that "Report" on a message writes. Pure text: nothing here sends anything.

#include <QDateTime>
#include <QString>
#include <QUrl>

namespace talq {

// Where reports go: the developer of TalQ.
inline constexpr const char *kReportAddress = "talq@ispcq.com";

struct ReportedMessage {
    QString author;     // display name, as shown beside the message
    QString text;       // plain text; empty, like fileName, when the person leaves it out
    QString link;       // the message's own link on its server
    QString fileName;   // of a shared file, if any
    QDateTime when;
    bool aiSummary = false; // not a person's message: the summary the server's AI wrote
};

inline QString reportSubject() { return QStringLiteral("TalQ: report of a message"); }

// English on purpose, like the subject: one person reads all of them.
inline QString reportBody(const QString &reason, const ReportedMessage &m)
{
    QString b = QStringLiteral("Reason: %1\n").arg(reason);
    if (m.aiSummary)
        b += QStringLiteral("Written by: the server's AI (chat summary)\n");
    else if (!m.author.isEmpty())
        b += QStringLiteral("Written by: %1\n").arg(m.author);
    if (m.when.isValid())
        b += QStringLiteral("Time: %1\n").arg(m.when.toUTC().toString(Qt::ISODate));
    if (!m.fileName.isEmpty())
        b += QStringLiteral("File: %1\n").arg(m.fileName);
    if (!m.link.isEmpty())
        b += QStringLiteral("Message: %1\n").arg(m.link);
    if (!m.text.isEmpty())
        b += QStringLiteral("\nText:\n%1\n").arg(m.text);
    return b;
}

// Windows passes a link of about 2,000 characters to the mail program, no more, and one
// Cyrillic letter takes six of them. The text is cut until the link fits.
inline constexpr int kMailLinkMax = 1900;

inline QByteArray reportMailLink(const QString &reason, ReportedMessage m)
{
    const auto link = [&](const ReportedMessage &r) {
        QString body = reportBody(reason, r);
        body.replace(QLatin1Char('\n'), QStringLiteral("\r\n"));
        return QByteArrayLiteral("mailto:") + kReportAddress
               + "?subject=" + QUrl::toPercentEncoding(reportSubject())
               + "&body=" + QUrl::toPercentEncoding(body);
    };
    QByteArray out = link(m);
    while (out.size() > kMailLinkMax && !m.text.isEmpty()) {
        int keep = int(m.text.size()) * 4 / 5;
        // Never between the two halves of an emoji.
        if (keep > 0 && m.text.at(keep - 1).isHighSurrogate())
            --keep;
        m.text.truncate(keep);
        ReportedMessage shown = m;
        if (!shown.text.isEmpty())
            shown.text += QStringLiteral(" [...]");
        out = link(shown);
    }
    return out;
}

} // namespace talq
