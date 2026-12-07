#include "ui/OrganisationDialog.h"

#include "core/Organisation.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QStackedWidget>
#include <QUrl>
#include <QVBoxLayout>

// The host with its registrable domain in bold, so a look-alike stands out.
QString OrganisationDialog::hostHtml(const QString &server)
{
    const QString host = QUrl(server).host();
    QStringList labels = host.split(QLatin1Char('.'));
    int keep = 2;
    static const QStringList kSecondLevel{QStringLiteral("co"), QStringLiteral("com"), QStringLiteral("org"),
                                          QStringLiteral("net"), QStringLiteral("ac"), QStringLiteral("gov"),
                                          QStringLiteral("edu")};
    if (labels.size() >= 3 && labels.last().size() == 2 && kSecondLevel.contains(labels.at(labels.size() - 2)))
        keep = 3;
    if (labels.size() <= keep)
        return QStringLiteral("<b>%1</b>").arg(host.toHtmlEscaped());
    const QString tail = labels.mid(labels.size() - keep).join(QLatin1Char('.'));
    const QString head = labels.mid(0, labels.size() - keep).join(QLatin1Char('.'));
    return head.toHtmlEscaped() + QStringLiteral(".<b>") + tail.toHtmlEscaped() + QStringLiteral("</b>");
}

OrganisationDialog::OrganisationDialog(Organisation *org, const QString &mirrorServer, QWidget *parent)
    : QDialog(parent)
    , m_org(org)
    , m_mirror(mirrorServer)
{
    setWindowTitle(tr("Use with an organisation"));
    setModal(true);
    setMinimumWidth(380);

    auto *outer = new QVBoxLayout(this);
    m_pages = new QStackedWidget(this);
    outer->addWidget(m_pages);

    // Page 1: the code.
    auto *codePage = new QWidget(m_pages);
    auto *cl = new QVBoxLayout(codePage);
    cl->setSpacing(10);
    auto *intro = new QLabel(tr("Enter the invite code you received from your organisation."), codePage);
    intro->setWordWrap(true);
    cl->addWidget(intro);
    m_code = new QLineEdit(codePage);
    m_code->setMaxLength(40);
    m_code->setPlaceholderText(QStringLiteral("XXXX-XXXX-XXXX-XXXX-X"));
    QFont mono = m_code->font();
    mono.setPixelSize(16);
    mono.setStyleHint(QFont::Monospace);
    m_code->setFont(mono);
    m_code->setMinimumHeight(36);
    cl->addWidget(m_code);
    // Optional: the organisation's own server, also asked for the brand file
    // (for a computer that cannot reach the public host).
    auto *serverLabel = new QLabel(tr("Organisation server (optional)"), codePage);
    cl->addWidget(serverLabel);
    m_server = new QLineEdit(codePage);
    m_server->setPlaceholderText(QStringLiteral("cloud.example.com"));
    m_server->setText(m_mirror);
    m_server->setMinimumHeight(32);
    cl->addWidget(m_server);
    auto *serverHint = new QLabel(tr("Only needed if this computer cannot reach public websites."), codePage);
    serverHint->setProperty("role", "muted");
    serverHint->setWordWrap(true);
    cl->addWidget(serverHint);
    m_error = new QLabel(codePage);
    m_error->setProperty("role", "danger");
    m_error->setWordWrap(true);
    m_error->hide();
    cl->addWidget(m_error);
    auto *codeButtons = new QHBoxLayout();
    codeButtons->addStretch();
    auto *cancel = new QPushButton(tr("Cancel"), codePage);
    m_continue = new QPushButton(tr("Continue"), codePage);
    m_continue->setProperty("variant", "primary");
    m_continue->setDefault(true);
    codeButtons->addWidget(cancel);
    codeButtons->addWidget(m_continue);
    cl->addLayout(codeButtons);
    m_pages->addWidget(codePage);

    // Page 2: the organisation's card.
    auto *cardPage = new QWidget(m_pages);
    auto *kl = new QVBoxLayout(cardPage);
    kl->setSpacing(8);
    m_cardLogo = new QLabel(cardPage);
    m_cardLogo->setAlignment(Qt::AlignCenter);
    kl->addWidget(m_cardLogo);
    m_cardName = new QLabel(cardPage);
    m_cardName->setAlignment(Qt::AlignCenter);
    QFont nf = m_cardName->font();
    nf.setPixelSize(20);
    nf.setWeight(QFont::DemiBold);
    m_cardName->setFont(nf);
    kl->addWidget(m_cardName);
    m_cardWelcome = new QLabel(cardPage);
    m_cardWelcome->setAlignment(Qt::AlignCenter);
    m_cardWelcome->setWordWrap(true);
    m_cardWelcome->setProperty("role", "secondary");
    kl->addWidget(m_cardWelcome);
    m_cardServer = new QLabel(cardPage);
    m_cardServer->setAlignment(Qt::AlignCenter);
    m_cardServer->setTextFormat(Qt::RichText);
    m_cardServer->setProperty("role", "secondary");
    kl->addWidget(m_cardServer);
    // The organisation's other ways in to that server (#185, spec 5.15 rule 4). "Use
    // this organisation" accepts exactly the doors shown here; each later receives the
    // app password, so none is ever taken without the user having seen it.
    m_cardDoors = new QLabel(cardPage);
    m_cardDoors->setAlignment(Qt::AlignCenter);
    m_cardDoors->setTextFormat(Qt::RichText);
    m_cardDoors->setWordWrap(true);
    m_cardDoors->setProperty("role", "secondary");
    m_cardDoors->hide();
    kl->addWidget(m_cardDoors);
    kl->addSpacing(8);
    auto *cardButtons = new QHBoxLayout();
    cardButtons->addStretch();
    auto *back = new QPushButton(tr("Back"), cardPage);
    auto *use = new QPushButton(tr("Use this organisation"), cardPage);
    use->setProperty("variant", "primary");
    use->setDefault(true);
    cardButtons->addWidget(back);
    cardButtons->addWidget(use);
    kl->addLayout(cardButtons);
    m_pages->addWidget(cardPage);

    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_code, &QLineEdit::returnPressed, m_continue, &QPushButton::click);
    connect(m_server, &QLineEdit::returnPressed, m_continue, &QPushButton::click);
    connect(m_continue, &QPushButton::clicked, this, [this]() {
        m_error->hide();
        setBusy(true);
        QString server = m_server->text().trimmed();
        if (!server.isEmpty() && !server.contains(QLatin1String("://")))
            server.prepend(QStringLiteral("https://"));
        m_org->lookUp(m_code->text(), server);
    });
    connect(m_org, &Organisation::lookUpFailed, this, [this](const QString &message) {
        setBusy(false);
        m_error->setText(message);
        m_error->show();
    });
    connect(m_org, &Organisation::candidateReady, this, [this]() {
        setBusy(false);
        showCard();
    });
    connect(back, &QPushButton::clicked, this, [this]() {
        m_org->cancelLookUp();
        m_pages->setCurrentIndex(0);
        m_code->setFocus();
    });
    connect(use, &QPushButton::clicked, this, [this]() {
        if (m_org->useCandidate())
            accept();
        else {
            m_pages->setCurrentIndex(0);
            m_error->setText(tr("The organisation could not be saved on this computer."));
            m_error->show();
        }
    });
    connect(this, &QDialog::rejected, m_org, &Organisation::cancelLookUp);
}

void OrganisationDialog::setBusy(bool busy)
{
    m_continue->setEnabled(!busy);
    m_code->setEnabled(!busy);
    m_server->setEnabled(!busy);
    m_continue->setText(busy ? tr("Checking…") : tr("Continue"));
}

void OrganisationDialog::showCard()
{
    const talq::org::BrandPayload *p = m_org->candidate();
    if (!p)
        return;
    const QPixmap logo = m_org->candidateLogo();
    m_cardLogo->setPixmap(logo.isNull() ? QPixmap()
                                        : logo.scaled(72, 72, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    m_cardName->setText(p->name);
    m_cardWelcome->setText(p->welcome);
    m_cardWelcome->setVisible(!p->welcome.isEmpty());
    m_cardServer->setText(tr("Server: %1").arg(hostHtml(p->server)));
    QStringList doors;
    for (const QString &door : p->entries)
        doors << hostHtml(door);
    m_cardDoors->setText(doors.isEmpty() ? QString() : tr("Also reachable through: %1").arg(doors.join(QStringLiteral(", "))));
    m_cardDoors->setVisible(!doors.isEmpty());
    m_pages->setCurrentIndex(1);
}
