#include "LoginWidget.h"
#include "core/Accounts.h"
#include "core/AuthManager.h"
#include "core/Organisation.h"
#include "ui/OrganisationDialog.h"
#include <QLineEdit>
#include <QPushButton>
#include <QLabel>
#include <QVBoxLayout>
#include <QPainter>
#include <QApplication>
#include <QPixmap>
#include <QUrl>

LoginWidget::LoginWidget(AuthManager *auth, QWidget *parent, bool adding)
    : QWidget(parent)
    , m_auth(auth)
    , m_adding(adding)
{
    auto *outerLayout = new QVBoxLayout(this);
    outerLayout->setAlignment(Qt::AlignCenter);

    auto *centerWidget = new QWidget(this);
    centerWidget->setMaximumWidth(320);
    auto *layout = new QVBoxLayout(centerWidget);
    layout->setAlignment(Qt::AlignCenter);
    layout->setSpacing(8);

    m_logoLabel = new QLabel(centerWidget);
    m_logoLabel->setPixmap(QPixmap(QStringLiteral(":/logo.png"))
                               .scaled(72, 72, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    m_logoLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_logoLabel);

    // The TalQ logo under the organisation's.
    m_subLogoLabel = new QLabel(centerWidget);
    m_subLogoLabel->setPixmap(QPixmap(QStringLiteral(":/logo.png"))
                                  .scaled(40, 40, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    m_subLogoLabel->setAlignment(Qt::AlignCenter);
    m_subLogoLabel->setVisible(false);
    layout->addWidget(m_subLogoLabel);

    m_nameLabel = new QLabel(QStringLiteral("TalQ"), centerWidget);
    m_nameLabel->setAlignment(Qt::AlignCenter);
    QFont nameFont;
    nameFont.setPixelSize(28);
    nameFont.setWeight(QFont::DemiBold);
    m_nameLabel->setFont(nameFont);
    layout->addWidget(m_nameLabel);

    m_welcomeLabel = new QLabel(centerWidget);
    m_welcomeLabel->setAlignment(Qt::AlignCenter);
    m_welcomeLabel->setWordWrap(true);
    m_welcomeLabel->setProperty("role", "secondary");
    m_welcomeLabel->hide();
    layout->addWidget(m_welcomeLabel);
    layout->addSpacing(20);

    m_serverCaption = new QLabel(tr("Server address"), centerWidget);
    QFont sf; sf.setPixelSize(11); sf.setWeight(QFont::DemiBold);
    m_serverCaption->setFont(sf);
    layout->addWidget(m_serverCaption);

    m_serverInput = new QLineEdit(centerWidget);
    m_serverInput->setPlaceholderText(tr("https://cloud.example.com"));
    QFont inputFont; inputFont.setPixelSize(14);
    m_serverInput->setFont(inputFont);
    m_serverInput->setMinimumHeight(36);
    layout->addWidget(m_serverInput);

    // An organisation fixes the server; it is shown, not edited.
    m_fixedServerLabel = new QLabel(centerWidget);
    m_fixedServerLabel->setAlignment(Qt::AlignCenter);
    m_fixedServerLabel->setProperty("role", "muted");
    m_fixedServerLabel->hide();
    layout->addWidget(m_fixedServerLabel);

    m_statusLabel = new QLabel(centerWidget);
    m_statusLabel->setProperty("role", "secondary");
    m_statusLabel->setAlignment(Qt::AlignCenter);
    m_statusLabel->setWordWrap(true);
    m_statusLabel->hide();
    layout->addWidget(m_statusLabel);

    m_errorLabel = new QLabel(centerWidget);
    m_errorLabel->setProperty("role", "danger");
    m_errorLabel->setAlignment(Qt::AlignCenter);
    m_errorLabel->setWordWrap(true);
    m_errorLabel->hide();
    layout->addWidget(m_errorLabel);

    layout->addSpacing(8);

    m_connectBtn = new QPushButton(tr("Connect"), centerWidget);
    m_connectBtn->setProperty("variant", "primary");
    m_connectBtn->setMinimumHeight(40);
    QFont btnFont; btnFont.setPixelSize(14); btnFont.setWeight(QFont::DemiBold);
    m_connectBtn->setFont(btnFont);
    layout->addWidget(m_connectBtn);

    m_orgButton = new QPushButton(centerWidget);
    m_orgButton->setFlat(true);
    m_orgButton->setCursor(Qt::PointingHandCursor);
    layout->addWidget(m_orgButton, 0, Qt::AlignCenter);

    m_accountsButton = new QPushButton(tr("Your other accounts"), centerWidget);
    m_accountsButton->setFlat(true);
    m_accountsButton->setCursor(Qt::PointingHandCursor);
    layout->addWidget(m_accountsButton, 0, Qt::AlignCenter);
    connect(m_accountsButton, &QPushButton::clicked, this, [this]() {
        emit otherAccountsWanted(m_accountsButton->mapToGlobal(QPoint(0, m_accountsButton->height())));
    });

    layout->addSpacing(24);

    m_versionLabel = new QLabel("v" + QApplication::applicationVersion(), centerWidget);
    m_versionLabel->setProperty("role", "muted");
    m_versionLabel->setAlignment(Qt::AlignCenter);
    QFont vf; vf.setPixelSize(10);
    m_versionLabel->setFont(vf);
    layout->addWidget(m_versionLabel);

    outerLayout->addWidget(centerWidget);

    connect(m_connectBtn, &QPushButton::clicked, this, [this]() {
        if (m_auth->isWaitingForBrowser()) {
            m_auth->cancelLogin();
        } else {
            const QString url = loginServer();
            if (!url.isEmpty())
                m_auth->startLogin(url);
        }
    });

    connect(m_serverInput, &QLineEdit::returnPressed, m_connectBtn, &QPushButton::click);

    connect(m_orgButton, &QPushButton::clicked, this, [this]() {
        Organisation *org = Organisation::instance();
        if (!org)
            return;
        if (org->isActive()) {
            org->clear();
            return;
        }
        OrganisationDialog dlg(org, m_serverInput->text().trimmed(), this);
        dlg.exec();
    });
    if (Organisation *org = Organisation::instance())
        connect(org, &Organisation::changed, this, &LoginWidget::applyLook);

    connect(m_auth, &AuthManager::waitingChanged, this, &LoginWidget::updateState);
    connect(m_auth, &AuthManager::errorChanged, this, &LoginWidget::updateState);
    connect(m_auth, &AuthManager::statusChanged, this, &LoginWidget::updateState);

    applyLook();
    updateState();
}

Organisation *LoginWidget::activeOrganisation() const
{
    Organisation *org = Organisation::instance();
    return !m_adding && org && org->isActive() ? org : nullptr;
}

QString LoginWidget::loginServer() const
{
    if (Organisation *org = activeOrganisation())
        return org->server();
    return m_serverInput->text().trimmed();
}

void LoginWidget::applyLook()
{
    Organisation *org = activeOrganisation();
    const bool active = org != nullptr;
    const QPixmap logo = org ? org->logo() : QPixmap(QStringLiteral(":/logo.png"));
    m_logoLabel->setPixmap(logo.scaled(72, 72, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    m_subLogoLabel->setVisible(active);
    m_nameLabel->setText(active ? org->appTitle() : QStringLiteral("TalQ"));
    const QString welcome = active ? org->welcome() : QString();
    m_welcomeLabel->setText(welcome);
    m_welcomeLabel->setVisible(!welcome.isEmpty());
    m_serverCaption->setVisible(!active);
    m_serverInput->setVisible(!active);
    m_fixedServerLabel->setText(active ? tr("Server: %1").arg(QUrl(org->server()).host()) : QString());
    m_fixedServerLabel->setVisible(active);
    m_orgButton->setText(active ? tr("Use without an organisation") : tr("Use with an organisation"));
    m_orgButton->setVisible(!m_adding);
}

void LoginWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    // Theme-driven (QApplication palette is set from PainterTheme.bgPrimary).
    p.fillRect(rect(), palette().color(QPalette::Window));
}

void LoginWidget::updateState()
{
    bool waiting = m_auth->isWaitingForBrowser();
    m_connectBtn->setText(waiting ? tr("Cancel") : tr("Connect"));
    m_serverInput->setEnabled(!waiting);
    m_orgButton->setEnabled(!waiting);
    const QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    m_accountsButton->setVisible(!m_adding && !waiting && talq::accounts::list(accounts).size() > 1);

    if (!m_auth->statusMessage().isEmpty() && !waiting) {
        m_statusLabel->setText(m_auth->statusMessage());
        m_statusLabel->show();
    } else if (waiting) {
        m_statusLabel->setText(tr("Waiting for browser login...\nComplete sign-in in your browser, then return here."));
        m_statusLabel->show();
    } else {
        m_statusLabel->hide();
    }

    if (!m_auth->errorMessage().isEmpty()) {
        m_errorLabel->setText(m_auth->errorMessage());
        m_errorLabel->show();
    } else {
        m_errorLabel->hide();
    }
}
