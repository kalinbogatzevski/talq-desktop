#pragma once

#include "ui/ReportMail.h"

#include <QDialog>

class QButtonGroup;
class QCheckBox;
class QLabel;
class QPushButton;
class PainterTheme;

// "Report" on a message: pick a reason, see what goes into the e-mail, and open it in the
// person's own mail program. TalQ itself sends nothing.
class ReportDialog : public QDialog
{
    Q_OBJECT
public:
    ReportDialog(const talq::ReportedMessage &message, const PainterTheme &theme, QWidget *parent = nullptr);

private:
    QString reason() const;                 // English, for the e-mail
    talq::ReportedMessage chosen() const;   // without the text when the box is not ticked
    void openMail();
    void copyReport();

    talq::ReportedMessage m_message;
    QButtonGroup *m_reasons = nullptr;
    QCheckBox *m_withText = nullptr;
    QLabel *m_note = nullptr;
    QPushButton *m_copy = nullptr;
};
