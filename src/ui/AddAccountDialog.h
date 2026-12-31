#pragma once

#include <QDialog>

class ApiClient;
class AuthManager;

// Signs in to one more account (core/Accounts.h) on its own connection, so the account on screen works on
// meanwhile. Accepted: slot() is the account to show.
class AddAccountDialog : public QDialog
{
    Q_OBJECT

public:
    explicit AddAccountDialog(QWidget *parent = nullptr);
    ~AddAccountDialog() override;

    QString slot() const { return m_slot; }
    // The account was in TalQ already; slot() is the one it had.
    bool wasKnown() const { return m_known; }

private:
    void signedIn();

    ApiClient *m_api;
    AuthManager *m_auth;
    QString m_slot;
    bool m_known = false;
};
