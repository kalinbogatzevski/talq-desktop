#pragma once

#include <QWidget>

class QLineEdit;
class QPushButton;
class QLabel;
class AuthManager;

class LoginWidget : public QWidget
{
    Q_OBJECT

public:
    // adding: for one more account beside the one on screen. It may be on any server, so the organisation
    // the app is used with neither fixes the address nor lends its look.
    explicit LoginWidget(AuthManager *auth, QWidget *parent = nullptr, bool adding = false);

signals:
    // Several accounts are in TalQ and the one on screen cannot sign in: one of the others, please.
    void otherAccountsWanted(const QPoint &globalPos);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    void updateState();
    void applyLook();          // the organisation's look
    QString loginServer() const;
    class Organisation *activeOrganisation() const;

    AuthManager *m_auth;
    const bool m_adding;
    QLineEdit *m_serverInput = nullptr;
    QPushButton *m_connectBtn = nullptr;
    QLabel *m_statusLabel = nullptr;
    QLabel *m_errorLabel = nullptr;
    QLabel *m_versionLabel = nullptr;
    QLabel *m_logoLabel = nullptr;
    QLabel *m_subLogoLabel = nullptr;
    QLabel *m_nameLabel = nullptr;
    QLabel *m_welcomeLabel = nullptr;
    QLabel *m_serverCaption = nullptr;
    QLabel *m_fixedServerLabel = nullptr;
    QPushButton *m_orgButton = nullptr;
    QPushButton *m_accountsButton = nullptr;
};
