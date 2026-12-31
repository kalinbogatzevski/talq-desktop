#include "ui/AddAccountDialog.h"

#include "core/Accounts.h"
#include "core/ApiClient.h"
#include "core/AuthManager.h"
#include "ui/LoginWidget.h"

#include <QSettings>
#include <QVBoxLayout>

AddAccountDialog::AddAccountDialog(QWidget *parent)
    : QDialog(parent)
    , m_api(new ApiClient(this))
    , m_auth(new AuthManager(m_api, this))
{
    setWindowTitle(tr("Add an account"));
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    m_auth->prepareNewAccount();
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(new LoginWidget(m_auth, this, /*adding*/ true));
    resize(420, 460);
    connect(m_auth, &AuthManager::loggedInChanged, this, [this]() {
        if (m_auth->isLoggedIn()) signedIn();
    });
}

AddAccountDialog::~AddAccountDialog()
{
    disconnect(m_auth, nullptr, this, nullptr);
    m_auth->cancelLogin();
    // Closed after the browser said yes, before the server said who it is: not an account anybody asked for.
    if (result() != QDialog::Accepted || m_known)
        m_auth->forgetNewAccount();
    // Its answers call into the sign-in, so they end while that is still there.
    m_api->cancelAll();
    delete m_auth;
}

void AddAccountDialog::signedIn()
{
    QSettings s(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    m_slot = m_auth->slot();
    QString other;
    if (talq::accounts::isDuplicate(s, m_slot, &other)) {
        m_known = true;
        m_slot = other;
        m_auth->handSignInTo(other);
    }
    accept();
}
