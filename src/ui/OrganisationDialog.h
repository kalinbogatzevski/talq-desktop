#pragma once
// "Use with an organisation": the invite code, then the organisation's card to confirm.

#include <QDialog>

class Organisation;
class QLabel;
class QLineEdit;
class QPushButton;
class QStackedWidget;

class OrganisationDialog : public QDialog
{
    Q_OBJECT

public:
    // mirrorServer: pre-fills the optional server field (a server typed on the sign-in screen).
    OrganisationDialog(Organisation *org, const QString &mirrorServer, QWidget *parent = nullptr);

    // An address's host as rich text, its registrable domain in bold so a look-alike
    // stands out. Also Settings' offer of a door the organisation added (#185).
    static QString hostHtml(const QString &server);

private:
    void showCard();
    void setBusy(bool busy);

    Organisation *m_org;
    QString m_mirror;
    QStackedWidget *m_pages = nullptr;
    QLineEdit *m_code = nullptr;
    QLineEdit *m_server = nullptr;
    QLabel *m_error = nullptr;
    QPushButton *m_continue = nullptr;
    QLabel *m_cardLogo = nullptr;
    QLabel *m_cardName = nullptr;
    QLabel *m_cardWelcome = nullptr;
    QLabel *m_cardServer = nullptr;
    QLabel *m_cardDoors = nullptr;   // "Also reachable through: ..." (#185)
};
