#include "ConversationInfoDialog.h"

#include "core/ApiClient.h"
#include "core/AvatarPaths.h"
#include "core/ConversationKind.h"
#include "core/NcUser.h"
#include "core/Talk25Rooms.h"
#include "core/ShiftStatusService.h"
#include "painter/PainterTheme.h"
#include "ui/ImageViewerDialog.h"
#include "ui/LineList.h"
#include "ui/ScreenFit.h"
#include "ui/SettingsParts.h"
#include "ui/TitleBarTint.h"
#include "ui/SearchFieldClear.h"

#include <QAccessible>
#include <QBuffer>
#include <QCheckBox>
#include <QCursor>
#include <QEvent>
#include <QPalette>
#include <QHBoxLayout>
#include <QFileDialog>
#include <QLabel>
#include <QLocale>
#include <QLineEdit>
#include <QIntValidator>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QImage>
#include <QImageReader>
#include <QKeyEvent>
#include <QPlainTextEdit>
#include <QNetworkReply>
#include <QDateTime>
#include <QDir>
#include <QPushButton>
#include <QProgressBar>
#include <QScreen>
#include <QScrollArea>
#include <QTextDocument>
#include <utility>
#include <QElapsedTimer>
#include <QShortcut>
#include <QShowEvent>
#include <QStackedWidget>
#include <QStyle>
#include <QVBoxLayout>
#include <QTimer>
#include <QWindow>
#include <QJsonObject>
#include <QJsonArray>
#include <QUrlQuery>
#include <QUrl>
#include <QDesktopServices>
#include <QPointer>
#include <QSet>
#include <QSettings>

namespace {
// Resolve the active theme (single source of truth = PainterTheme), so the
// bot chrome below tints from the user's theme accent rather than a hardcoded
// dark-theme literal. Reads the same QSettings key MainWindow/SettingsDialog
// persist the picker to.
PainterTheme activeTheme()
{
    QSettings s("TalQ", "TalQ");
    s.beginGroup("Theme");
    const QString id = s.value("theme",
        PainterTheme::themeId(PainterTheme::Theme::Vivid)).toString();
    s.endGroup();
    return PainterTheme(PainterTheme::themeFromId(id, PainterTheme::Theme::Vivid));
}

// The chat's picture in its two places: the column on the left and "Name and picture". A group is a ROUNDED
// SQUARE whose radius is a quarter of the side, as in the chat list and the chat's header; anything else a disc.
constexpr int kAvatarPx = 72;
constexpr int kNavAvatarPx = 36;
constexpr int kNoteToSelf = 6;
constexpr int kLongestDescription = 2000;   // the server's limit

QPixmap roundedPicture(const QImage &img, int px, int roomType, qreal dpr)
{
    const int side = qRound(px * dpr);
    QPixmap pm = QPixmap::fromImage(PainterTheme::cropToRoundedSquare(
        img, side, talq::isGroupConversation(roomType) ? side / 4 : side / 2));
    pm.setDevicePixelRatio(dpr);
    return pm;
}

QPixmap letterPicture(const QString &name, int px, int roomType, qreal dpr)
{
    const PainterTheme th = activeTheme();
    QImage img(qRound(px * dpr), qRound(px * dpr), QImage::Format_ARGB32_Premultiplied);
    const QColor fill = PainterTheme::authorColor(name);
    img.fill(fill);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    QFont f = QApplication::font();
    f.setPixelSize(qRound(px * dpr * 0.42));
    f.setWeight(QFont::DemiBold);
    p.setFont(f);
    p.setPen(th.inkOn(fill));
    p.drawText(img.rect(), Qt::AlignCenter, name.trimmed().isEmpty() ? QStringLiteral("#") : name.trimmed().left(1).toUpper());
    p.end();
    return roundedPicture(img, px, roomType, dpr);
}

// A picture from the server; a drawing (a group without a picture of its own) is made at the size asked for.
QImage decodePicture(const QByteArray &bytes, int px)
{
    QBuffer buffer;
    buffer.setData(bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    if (reader.format().startsWith("svg"))
        reader.setScaledSize(talq::avatarpaths::rasterSizeForVector(reader.size(), px));
    return reader.read();
}

// A link the server sent goes to the browser only when it is a page on the web, never to a program on this computer.
bool isWebAddress(const QString &link)
{
    const QUrl u(link);
    return (u.scheme() == QLatin1String("https") || u.scheme() == QLatin1String("http")) && !u.host().isEmpty();
}

// A person, as against a group or a team that is in the room as such.
bool isPerson(const QString &actorType) { return actorType.isEmpty() || actorType == QLatin1String("users"); }

// The row a list shows when it could not be read.
const QString kRetry = QStringLiteral("//retry");
const QString kRetrySearch = QStringLiteral("//retry-search");
const QString kFurther = QStringLiteral("//further");
talq::LineList::Line retryLine(const QString &what, const QString &id = kRetry)
{
    talq::LineList::Line l;
    l.title = what;
    l.sub = QObject::tr("The server did not answer as expected.");
    l.glyph = QStringLiteral("\uE7BA");
    l.action = QObject::tr("Try again");
    l.click = true;
    l.id = id;
    return l;
}

QString peopleGlyph() { return QStringLiteral("\uE716"); }

QString roleLabel(int pt)
{
    using R = RoomParticipant;
    switch (pt) {
    case R::Owner:          return QObject::tr("Owner");
    case R::Moderator:      return QObject::tr("Moderator");
    case R::GuestModerator: return QObject::tr("Guest moderator");
    case R::Guest:          return QObject::tr("Guest");
    case R::UserSelfJoined: return QObject::tr("Joined by link");
    default:                return QObject::tr("Member");
    }
}

} // namespace

ConversationInfoDialog::ConversationInfoDialog(ApiClient *api,
                                               const QString &token,
                                               const QString &currentName,
                                               const QString &currentDescription,
                                               int roomType,
                                               int myParticipantType,
                                               QWidget *parent)
    : QDialog(parent), m_api(api), m_token(token),
      m_roomType(roomType), m_myType(myParticipantType),
      m_name(currentName), m_description(currentDescription)
{
    m_amOwnerOrMod = (myParticipantType == RoomParticipant::Owner
                      || myParticipantType == RoomParticipant::Moderator);
    m_canAdd = m_amOwnerOrMod && roomType != 1 && roomType != kNoteToSelf;
    setModal(true);
    setMinimumSize(480, 420);
    resize(800, 640);
    buildWindow();
    applyChrome();
    layoutNav();
    openPage(roomType == 1 ? About : Members);

    fetchRoomAvatar();
    refreshParticipants();
    refreshBots();
    refreshSharedFiles();
}

QVBoxLayout *ConversationInfoDialog::addPage(Page page, const QString &glyph, const QString &title,
                                             const QString &about, bool scrolls)
{
    auto *b = new talq::settingsui::NavButton(glyph, title, m_nav);
    connect(b, &QPushButton::clicked, this, [this, page]() { openPage(page); });
    m_nav->layout()->addWidget(b);
    m_navButtons[page] = b;

    auto *content = new QWidget;
    auto *lay = new QVBoxLayout(content);
    // A list's rows reach 8 px past the text on both sides, for their hover.
    lay->setContentsMargins(scrolls ? 32 : 24, 24, scrolls ? 32 : 24, 0);
    const int inset = scrolls ? 0 : 8;
    lay->setSpacing(0);
    auto *t = new QLabel(title, content);
    t->setProperty("role", "sectionTitle");
    t->setContentsMargins(inset, 0, 0, 0);
    lay->addWidget(t);
    auto *a = new QLabel(about, content);
    a->setProperty("role", "rowDesc");
    a->setWordWrap(true);
    a->setContentsMargins(inset, 2, inset, 10);
    lay->addWidget(a);
    if (page == Members) m_memberCount = a;
    else if (about.isEmpty()) a->setFixedHeight(8);

    if (scrolls) {
        auto *area = new QScrollArea(m_pages);
        area->setFrameShape(QFrame::NoFrame);
        area->setWidgetResizable(true);
        area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        area->setWidget(content);
        m_pages->addWidget(area);
    } else {
        m_pages->addWidget(content);
    }
    return lay;
}

void ConversationInfoDialog::buildWindow()
{
    using talq::settingsui::Row;
    using talq::settingsui::Switch;

    auto *root = new QHBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    m_nav = new QWidget(this);
    m_nav->setObjectName(QStringLiteral("chatInfoNav"));
    m_nav->setAttribute(Qt::WA_StyledBackground);
    auto *nav = new QVBoxLayout(m_nav);
    nav->setContentsMargins(8, 14, 8, 10);
    nav->setSpacing(2);

    // Which chat this is, above its sections.
    auto *who = new QHBoxLayout;
    who->setContentsMargins(2, 0, 4, 0);
    who->setSpacing(10);
    m_navAvatar = new QLabel(m_nav);
    m_navAvatar->setFixedSize(kNavAvatarPx, kNavAvatarPx);
    who->addWidget(m_navAvatar);
    m_navName = new QLabel(m_nav);
    m_navName->setProperty("role", "groupTitle");
    m_navName->setTextFormat(Qt::PlainText);
    who->addWidget(m_navName, 1);
    nav->addLayout(who);
    nav->addSpacing(12);

    auto *right = new QVBoxLayout;
    right->setContentsMargins(0, 0, 0, 0);
    right->setSpacing(0);
    m_pages = new QStackedWidget(this);
    right->addWidget(m_pages, 1);
    m_status = new QLabel(this);
    m_status->setProperty("role", "secondary");
    m_status->setTextFormat(Qt::PlainText);
    m_status->setWordWrap(true);
    m_undo = new QPushButton(tr("Undo"), this);
    m_undo->setProperty("variant", "ghost");
    m_undo->setObjectName(QStringLiteral("undo"));
    m_undo->setCursor(Qt::PointingHandCursor);
    m_undo->setSizePolicy([this]() { QSizePolicy p = m_undo->sizePolicy(); p.setRetainSizeWhenHidden(true); return p; }());
    m_undo->hide();
    connect(m_undo, &QPushButton::clicked, this, [this]() { if (const auto back = m_undoes) back(); });
    // Always there, so that nothing moves when it speaks.
    auto *statusRow = new QHBoxLayout;
    statusRow->setContentsMargins(32, 6, 20, 8);
    statusRow->setSpacing(8);
    statusRow->addWidget(m_status, 1);
    statusRow->addWidget(m_undo);
    right->addLayout(statusRow);
    root->addWidget(m_nav);
    root->addLayout(right, 1);

    // ── Members ───────────────────────────────────────────
    auto *members = addPage(Members, peopleGlyph(), tr("Members"), QString(), false);
    m_find = new QLineEdit(this);
    m_find->setPlaceholderText(m_canAdd ? tr("Add someone, or find a member") : tr("Find a member"));
    m_find->setAccessibleName(m_find->placeholderText());
    m_find->setFixedHeight(36);
    // The same clear "x" and Esc as the chat-list search: the first Esc empties it, the next one closes.
    talq::searchclear::attach(m_find, activeTheme());
    m_find->installEventFilter(this);
    auto *findRow = new QHBoxLayout;
    findRow->setContentsMargins(8, 0, 8, 0);
    findRow->addWidget(m_find);
    members->addLayout(findRow);
    members->addSpacing(8);
    m_people = new talq::LineList(this);
    m_people->setAccessibleName(tr("Members"));
    members->addWidget(m_people, 1);
    m_addDebounce = new QTimer(this);
    m_addDebounce->setSingleShot(true);
    m_addDebounce->setInterval(250);
    connect(m_find, &QLineEdit::textChanged, this, &ConversationInfoDialog::onFindChanged);
    connect(m_addDebounce, &QTimer::timeout, this, &ConversationInfoDialog::runAddSearch);
    m_people->onPictureNeeded = [this](const QString &id) { fetchPicture(id); };
    m_people->onMenu = [this](const talq::LineList::Line &l, const QPoint &at) { memberMenu(l.number, at); };
    m_people->onClick = [this](const talq::LineList::Line &l, const QRect &row) {
        if (l.id == kRetrySearch)     onFindChanged();
        else if (l.id == kRetry)      refreshParticipants();
        else if (!l.action.isEmpty()) addPerson(l.id, l.extra, l.title);
        else                     emit personCardRequested(l.id, l.title, row);
    };

    // ── Name and picture ──────────────────────────────────
    const bool canEdit = m_amOwnerOrMod && m_roomType != 1 && m_roomType != kNoteToSelf;
    auto *about = addPage(About, QStringLiteral("\uE946"), tr("About"),
                          canEdit ? tr("Everyone in the chat sees this. Each change is saved when you leave its field.")
                          : m_roomType == kNoteToSelf ? tr("Your own notes. Nobody else sees them.")
                          : m_roomType == 1 ? tr("A chat between the two of you.")
                                            : tr("Only moderators can change this."), true);
    auto *avRow = new QHBoxLayout;
    avRow->setSpacing(18);
    m_avatar = new QPushButton(this);
    m_avatar->setObjectName(QStringLiteral("picture"));
    m_avatar->setFixedSize(kAvatarPx + 8, kAvatarPx + 8);   // the focus ring goes around it
    m_avatar->setIconSize(QSize(kAvatarPx, kAvatarPx));
    m_avatar->setCursor(Qt::PointingHandCursor);
    m_avatar->setToolTip(tr("View picture"));
    m_avatar->setAccessibleName(tr("View picture"));
    m_avatar->setFocusPolicy(Qt::TabFocus);
    connect(m_avatar, &QPushButton::clicked, this, &ConversationInfoDialog::showRoomPicture);
    avRow->addWidget(m_avatar, 0, Qt::AlignTop);
    auto *avCol = new QVBoxLayout;
    avCol->setSpacing(6);
    avCol->addStretch(1);
    if (canEdit) {
        m_changeAvatarBtn = new QPushButton(tr("Change picture…"), this);
        m_changeAvatarBtn->setProperty("variant", "default");
        m_changeAvatarBtn->setCursor(Qt::PointingHandCursor);
        connect(m_changeAvatarBtn, &QPushButton::clicked, this, &ConversationInfoDialog::onChangeAvatar);
        m_removeAvatarBtn = new QPushButton(tr("Remove"), this);
        m_removeAvatarBtn->setAccessibleName(tr("Remove the picture"));
        m_removeAvatarBtn->setProperty("variant", "ghost");
        m_removeAvatarBtn->setCursor(Qt::PointingHandCursor);
        m_removeAvatarBtn->hide();
        connect(m_removeAvatarBtn, &QPushButton::clicked, this, &ConversationInfoDialog::removePicture);
        auto *picButtons = new QHBoxLayout;
        picButtons->setSpacing(4);
        picButtons->addWidget(m_changeAvatarBtn);
        picButtons->addWidget(m_removeAvatarBtn);
        picButtons->addStretch(1);
        avCol->addLayout(picButtons);
        m_avatarProgress = new QProgressBar(this);
        m_avatarProgress->setRange(0, 0);
        m_avatarProgress->setTextVisible(false);
        m_avatarProgress->setFixedHeight(4);
        m_avatarProgress->hide();
        avCol->addWidget(m_avatarProgress);
    } else {
        auto *text = new QLabel(m_description.trimmed().isEmpty() && m_roomType != 1 ? tr("No description.") : m_description, this);
        text->setTextFormat(Qt::PlainText);
        text->setWordWrap(true);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse);
        avCol->addWidget(text);
    }
    avCol->addStretch(1);
    avRow->addLayout(avCol, 1);
    about->addSpacing(6);
    about->addLayout(avRow);

    const auto label = [this, about](const QString &text, QWidget *of) {
        auto *l = new QLabel(text, this);
        l->setProperty("role", "rowName");
        l->setContentsMargins(0, 20, 0, 6);
        if (of) l->setBuddy(of);
        about->addWidget(l);
    };
    if (canEdit) {
        m_nameEdit = new QLineEdit(m_name, this);
        m_nameEdit->setObjectName("name");
        m_nameEdit->setAccessibleName(tr("Name"));
        m_nameEdit->setMaxLength(255);
        m_nameEdit->setFixedHeight(38);
        m_nameEdit->installEventFilter(this);
        connect(m_nameEdit, &QLineEdit::editingFinished, this, [this]() { saveName(); });
        label(tr("Name"), m_nameEdit);
        about->addWidget(m_nameEdit);
        m_name = m_nameEdit->text().trimmed();
        m_descEdit = new QPlainTextEdit(m_description, this);
        m_description = m_descEdit->toPlainText();
        m_descEdit->setAccessibleName(tr("Description"));
        m_descEdit->setPlaceholderText(tr("What this chat is for"));
        m_descEdit->setTabChangesFocus(true);
        connect(m_descEdit, &QPlainTextEdit::textChanged, this, [this]() {
            const int size = int(m_descEdit->toPlainText().size());
            if (size > kLongestDescription) say(tr("Too long by %1: a description can have 2000 characters.").arg(size - kLongestDescription), true);
            else if (m_descTooLong)         say(QString());
            m_descTooLong = size > kLongestDescription;
        });
        m_descEdit->setFrameShape(QFrame::NoFrame);
        m_descEdit->viewport()->setAutoFillBackground(false);
        m_descEdit->installEventFilter(this);
        label(tr("Description"), m_descEdit);
        // The border is a frame of its own: the sheet's is not painted on a text box here.
        m_descBox = new QFrame(this);
        m_descBox->setObjectName(QStringLiteral("descBox"));
        m_descBox->setFixedHeight(96);
        auto *boxLay = new QVBoxLayout(m_descBox);
        boxLay->setContentsMargins(7, 5, 3, 5);
        boxLay->addWidget(m_descEdit);
        about->addWidget(m_descBox);
    }

    // Talk 25 room kind. Built hidden and filled by setTalk25State(); an ordinary room never shows it.
    m_kindBox = new QWidget(this);
    auto *kindLay = new QVBoxLayout(m_kindBox);
    kindLay->setContentsMargins(0, 20, 0, 0);
    kindLay->setSpacing(8);
    m_kindLabel = new QLabel(m_kindBox);
    m_kindLabel->setWordWrap(true);
    m_kindLabel->setProperty("role", "secondary");
    kindLay->addWidget(m_kindLabel);
    m_preserveHint = new QLabel(m_kindBox);
    m_preserveHint->setWordWrap(true);
    m_preserveHint->setProperty("role", "secondary");
    kindLay->addWidget(m_preserveHint);
    m_keepRow = new QWidget(m_kindBox);
    auto *keepLay = new QVBoxLayout(m_keepRow);
    keepLay->setContentsMargins(0, 0, 0, 0);
    keepLay->setSpacing(8);
    m_keepLabel = new QLabel(m_keepRow);
    m_keepLabel->setWordWrap(true);
    keepLay->addWidget(m_keepLabel);
    m_keepBtn = new QPushButton(tr("Keep this chat"), m_keepRow);
    m_keepBtn->setProperty("variant", "primary");
    m_keepBtn->setCursor(Qt::PointingHandCursor);
    keepLay->addWidget(m_keepBtn, 0, Qt::AlignLeft);
    kindLay->addWidget(m_keepRow);
    m_kindBox->hide();
    about->addWidget(m_kindBox);
    connect(m_keepBtn, &QPushButton::clicked, this, &ConversationInfoDialog::onKeepClicked);

    // Dial-in, filled by setSipInfo(); a room without SIP never shows it.
    m_sipLabel = new QLabel(this);
    m_sipLabel->setWordWrap(true);
    m_sipLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_sipLabel->setContentsMargins(0, 20, 0, 0);
    m_sipLabel->hide();
    about->addWidget(m_sipLabel);
    about->addSpacing(16);
    about->addStretch(1);

    // ── Files ─────────────────────────────────────────────
    auto *files = addPage(Files, QStringLiteral("\uE8A5"), tr("Files"),
                          tr("What was shared here, newest first."), false);
    m_files = new talq::LineList(this);
    m_files->setAccessibleName(tr("Files"));
    m_files->onClick = [this](const talq::LineList::Line &l, const QRect &) {
        if (l.id == kFurther) refreshSharedFiles();
        else if (l.number > 0)                  viewPicture(l.title, QStringLiteral("/index.php/core/preview?fileId=%1&x=2048&y=2048&a=1").arg(l.number));
        else if (isWebAddress(l.id))             QDesktopServices::openUrl(QUrl(l.id));
    };
    m_findFile = new QLineEdit(this);
    m_findFile->setPlaceholderText(tr("Find a file"));
    m_findFile->setAccessibleName(tr("Find a file"));
    m_findFile->setFixedHeight(36);
    talq::searchclear::attach(m_findFile, activeTheme());
    m_findFile->installEventFilter(this);
    connect(m_findFile, &QLineEdit::textChanged, this, [this]() { showFiles(); m_files->scrollToTop(); });
    auto *findFileRow = new QHBoxLayout;
    findFileRow->setContentsMargins(8, 0, 8, 0);
    findFileRow->addWidget(m_findFile);
    files->addLayout(findFileRow);
    files->addSpacing(8);
    files->addWidget(m_files, 1);

    // ── Bots ──────────────────────────────────────────────
    auto *bots = addPage(Bots, QStringLiteral("\uE99A"), tr("Bots"),
                         tr("Automatic helpers that read this chat and can write in it."), true);
    m_botsContainer = new QWidget(this);
    m_botsLayout = new QVBoxLayout(m_botsContainer);
    m_botsLayout->setContentsMargins(0, 0, 0, 0);
    m_botsLayout->setSpacing(0);
    bots->addWidget(m_botsContainer);
    m_addBotLink = new talq::settingsui::Link(tr("Add another bot"), this);
    m_addBotLink->setFocusPolicy(Qt::TabFocus);
    m_addBotLink->setVisible(m_amOwnerOrMod);
    bots->addSpacing(16);
    bots->addWidget(m_addBotLink, 0, Qt::AlignLeft);
    m_moreBots = new QWidget(this);
    m_moreBots->hide();
    auto *more = new QVBoxLayout(m_moreBots);
    more->setContentsMargins(0, 8, 0, 0);
    more->setSpacing(0);
    m_serverBots = new QVBoxLayout;
    m_serverBots->setSpacing(0);
    more->addLayout(m_serverBots);
    // The server lists its bots to administrators only; anybody else has the number from one.
    auto *byNumber = new QWidget(m_moreBots);
    auto *byRow = new QHBoxLayout(byNumber);
    byRow->setContentsMargins(0, 0, 0, 0);
    byRow->setSpacing(8);
    auto *number = m_botNumber = new QLineEdit(byNumber);
    number->setAccessibleName(tr("Bot number"));
    number->setPlaceholderText(tr("e.g. 3"));
    number->setValidator(new QIntValidator(1, 999999, number));
    number->setFixedSize(90, 34);
    auto *turnOn = new QPushButton(tr("Add"), byNumber);
    turnOn->setProperty("variant", "default");
    turnOn->setCursor(Qt::PointingHandCursor);
    turnOn->setEnabled(false);
    byRow->addWidget(number);
    byRow->addWidget(turnOn);
    more->addWidget(new Row(tr("Add by number"), tr("The server's administrator knows each bot's number."), byNumber));
    connect(number, &QLineEdit::textChanged, turnOn, [turnOn](const QString &t) { turnOn->setEnabled(t.toInt() > 0); });
    connect(number, &QLineEdit::returnPressed, turnOn, &QPushButton::click);
    connect(turnOn, &QPushButton::clicked, this, [this, number]() { switchBot(number->text().toInt(), tr("Bot %1").arg(number->text()), true); });
    connect(m_addBotLink, &QPushButton::toggled, this, [this](bool open) {
        m_moreBots->setVisible(open);
        if (open) loadServerBots();
    });
    bots->addWidget(m_moreBots);
    bots->addSpacing(16);
    bots->addStretch(1);

    // ── Leave or delete ───────────────────────────────────
    const bool owner = m_myType == RoomParticipant::Owner;
    auto *leave = addPage(Leave, QStringLiteral("\uF3B1"), owner ? tr("Leave or delete") : m_amOwnerOrMod || m_roomType == 1 ? tr("Leave or clear") : tr("Leave"),
                          m_amOwnerOrMod || m_roomType == 1 ? tr("Leaving is only about you. The rest is about everybody in the chat.") : QString(), true);
    const auto action = [this, leave](const QString &name, const QString &button, const char *look, Row *&row, QPushButton *&b) {
        b = new QPushButton(button, this);
        b->setProperty("variant", look);
        b->setCursor(Qt::PointingHandCursor);
        row = new Row(name, QString(), b);
        leave->addWidget(row);
    };
    action(tr("Leave this chat"), tr("Leave"), "default", m_leaveRow, m_leaveBtn);
    auto *all = new QLabel(tr("For everyone"), this);
    all->setProperty("role", "groupTitle");
    all->setContentsMargins(0, 24, 0, 2);
    all->setVisible(m_amOwnerOrMod || m_roomType == 1);
    leave->addWidget(all);
    m_preserveCheck = new Switch;
    m_preserveRow = new Row(tr("Preserve this chat"),
        tr("Protects it: it cannot be deleted, its history cannot be cleared, and who can join or "
           "find it stays as it is."), m_preserveCheck);
    m_preserveRow->hide();
    leave->addWidget(m_preserveRow);
    connect(m_preserveCheck, &QCheckBox::clicked, this, &ConversationInfoDialog::onPreserveToggled);
    action(tr("Clear the history"), tr("Clear history"), "danger", m_clearRow, m_clearHistoryBtn);
    action(tr("Delete this chat"), tr("Delete"), "danger", m_deleteRow, m_deleteBtn);
    // Moderators and owners may clear it, and both parties of a one-to-one.
    m_clearRow->setVisible(m_amOwnerOrMod || m_roomType == 1);
    m_deleteRow->setVisible(owner);
    leave->addSpacing(16);
    leave->addStretch(1);
    connect(m_leaveBtn,  &QPushButton::clicked, this, &ConversationInfoDialog::onLeaveClicked);
    connect(m_clearHistoryBtn, &QPushButton::clicked, this, &ConversationInfoDialog::onClearHistoryClicked);
    connect(m_deleteBtn, &QPushButton::clicked, this, &ConversationInfoDialog::onDeleteClicked);

    nav->addStretch(1);
    auto *find = new QShortcut(QKeySequence::Find, this);
    connect(find, &QShortcut::activated, this, [this]() {
        const bool files = m_pages->currentIndex() == Files;
        if (!files) openPage(Members);
        (files ? m_findFile : m_find)->setFocus();
        (files ? m_findFile : m_find)->selectAll();
    });
    const auto step = [this](const QKeySequence &keys, int by) {
        auto *k = new QShortcut(keys, this);
        connect(k, &QShortcut::activated, this, [this, by]() {
            openPage(Page((m_pages->currentIndex() + by + PageCount) % PageCount));
        });
    };
    step(QKeySequence(Qt::CTRL | Qt::Key_Tab), 1);
    step(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Tab), -1);
    // Tab: the sections, then the open one from top to bottom, then the status line's button.
    QWidget *last = m_navButtons[0];
    const auto next = [&last](QWidget *w) { if (w != last) { QWidget::setTabOrder(last, w); last = w; } };
    for (auto *b : m_navButtons) next(b);
    for (int i = 0; i < m_pages->count(); ++i)
        for (QWidget *w : m_pages->widget(i)->findChildren<QWidget *>())
            if (w->focusPolicy() & Qt::TabFocus) next(w);
    next(m_undo);
    // Enter in a field is never a press of some button.
    for (QPushButton *b : findChildren<QPushButton *>()) b->setAutoDefault(false);
    applyTalk25State();
}

void ConversationInfoDialog::openPage(Page page)
{
    // What was said belongs to the section it was said in. Before the switch: leaving a field saves it, and says so.
    // What can still be undone or tried again stays.
    if (m_pages->currentIndex() != page && !m_undoes) say(QString());
    // A page that goes takes its focus along; without this Qt would light up the first thing on the next one.
    if (QWidget *f = focusWidget(); f && m_pages->isAncestorOf(f) && m_pages->currentIndex() != page) m_pages->setFocus();
    m_pages->setCurrentIndex(page);
    for (int i = 0; i < PageCount; ++i) m_navButtons[i]->setChecked(i == page);
    if (page == Members) m_find->setFocus();
}

void ConversationInfoDialog::layoutNav()
{
    if (!m_pages || !m_navButtons[Leave]) return;   // the first size comes while the window is being built
    const bool compact = width() < 640;
    m_nav->setFixedWidth(compact ? 56 : 214);
    m_navName->setVisible(!compact);
    for (auto *b : m_navButtons) b->setCompact(compact);
    showIdentity();
}

void ConversationInfoDialog::showIdentity()
{
    QFont f = font();
    f.setPixelSize(15);
    f.setWeight(QFont::DemiBold);   // as role="groupTitle" draws it
    m_navName->setText(QFontMetrics(f).elidedText(m_name.simplified(), Qt::ElideRight, 214 - 16 - 54));
    m_navName->setToolTip(m_name.toHtmlEscaped());
    // The chat is named in the title bar too: a narrow window has no room for it on the left.
    setWindowTitle(tr("Chat info: %1").arg(m_name.simplified()));
    applyAvatarPixmap(m_picture);
}

void ConversationInfoDialog::applyAvatarPixmap(const QImage &img)
{
    m_picture = img;
    const qreal dpr = devicePixelRatioF();
    const auto at = [&](int px) {
        return img.isNull() ? letterPicture(m_name, px, m_roomType, dpr) : roundedPicture(img, px, m_roomType, dpr);
    };
    m_avatar->setIcon(at(kAvatarPx));
    m_navAvatar->setPixmap(at(kNavAvatarPx));
    if (m_removeAvatarBtn) m_removeAvatarBtn->setVisible(m_hadPicture);
}

void ConversationInfoDialog::say(const QString &text, bool error, const std::function<void()> &undo)
{
    m_status->setProperty("role", error ? "danger" : "secondary");
    m_status->setText(text);
    m_undoes = undo;
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    if (!text.isEmpty()) {   // said to a screen reader too
        QAccessibleAnnouncementEvent said(m_status, text);
        QAccessible::updateAccessibility(&said);
    }
#endif
    m_undo->setText(error ? tr("Try again") : tr("Undo"));
    const bool had = m_undo->hasFocus();
    m_undo->setVisible(bool(undo));
    if (had && !undo) m_pages->currentWidget()->setFocus();
}

// What went wrong, why, and a way to try it again.
void ConversationInfoDialog::fail(const QString &what, const QString &why, const std::function<void()> &again)
{
    say(why.isEmpty() ? what : what + QLatin1Char(' ') + why, true, again);
}

bool ConversationInfoDialog::confirm(const QString &title, const QString &text, const QString &verb)
{
    QMessageBox box(QMessageBox::NoIcon, m_name, title, QMessageBox::Cancel, this);
    box.setTextFormat(Qt::PlainText);   // names come from the server
    box.setInformativeText(text);
    box.setFont(QApplication::font());
    box.setStyleSheet(QStringLiteral("QLabel#qt_msgbox_label { font-size: 15px; font-weight: 600; }"
                                     "QLabel#qt_msgbox_informativelabel { font-size: 13px; min-width: 320px; }"));
    talq::tintTitleBar(&box, activeTheme());
    QPushButton *yes = box.addButton(verb, QMessageBox::DestructiveRole);
    yes->setProperty("variant", "danger");
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    return box.clickedButton() == yes;
}

void ConversationInfoDialog::resizeEvent(QResizeEvent *e)
{
    QDialog::resizeEvent(e);
    layoutNav();
}

void ConversationInfoDialog::keyPressEvent(QKeyEvent *e)
{
    // Typing with no field to type in finds a member.
    const QString text = e->text();
    if (m_pages->currentIndex() == Members && !text.isEmpty() && text.at(0).isLetterOrNumber()
        && !(e->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
        m_find->setFocus();
        m_find->insert(text);
        e->accept();
        return;
    }
    QDialog::keyPressEvent(e);
}

void ConversationInfoDialog::done(int result)
{
    // Closed with a change still in its field, or something on its way: the window goes when the server has it.
    // After a refusal it stays and says so; closing it again with the same text leaves the change behind. A server
    // that does not answer holds it for ten seconds at the most.
    const QString typed = m_nameEdit ? m_nameEdit->text().trimmed() + QChar(0) + m_descEdit->toPlainText() : QString();
    const bool unsaved = m_nameEdit && ((!m_nameEdit->text().trimmed().isEmpty() && m_nameEdit->text().trimmed() != m_name)
                                        || m_descEdit->toPlainText() != m_description);
    const bool given = typed == m_refusedWith;
    if (m_gone || (!(unsaved && !given) && !m_pictureOnItsWay)) { QDialog::done(result); return; }
    if (m_closeAsked.isValid()) {                       // asked before, and still waiting
        if (m_closeAsked.elapsed() > 10'000) QDialog::done(result);
        return;
    }
    m_closeAsked.start();
    openPage(About);
    if (!unsaved || given) return;                      // pictureBusy(false) comes back here
    const auto refused = [this, typed]() {
        m_closeAsked.invalidate();
        m_refusedWith = typed;
        m_status->setText(m_status->text() + QLatin1Char(' ') + tr("Close again to leave without saving."));
    };
    saveName([this, result, refused](bool ok) {
        if (!ok) { refused(); return; }                 // the description waits for the next try
        saveDescription([this, result, refused](bool ok) {
            if (!ok) { refused(); return; }
            m_closeAsked.invalidate();
            if (m_pictureOnItsWay) m_closeAsked.start();
            else                   QDialog::done(result);
        });
    });
}

void ConversationInfoDialog::applyChrome()
{
    const PainterTheme t = activeTheme();
    const auto hx = [](const QColor &c) { return c.name(QColor::HexRgb); };
    setStyleSheet(QStringLiteral(
        "QWidget#chatInfoNav { background: %1; border-right: 1px solid %2; }"
        "QLineEdit, QFrame#descBox { background: %3; color: %4; border: 1px solid %7; border-radius: 8px;"
        "  padding: 0 10px; font-size: 14px; }"
        "QFrame#descBox { padding: 0; }"
        "QPlainTextEdit { background: transparent; border: none; padding: 0; color: %4; font-size: 14px; }"
        "QLineEdit:focus, QFrame#descBox[editing=\"true\"] { border-color: %5; }"
        "QPushButton#undo { color: %6; font-weight: 600; padding: 5px 12px; }")
        .arg(hx(t.bgSidebar), hx(t.divider), hx(t.bgSurface), hx(t.textPrimary), hx(t.accent), hx(t.accentText), hx(t.textMuted))
        + QStringLiteral("QPushButton#picture { background: transparent; border: 2px solid transparent; border-radius: 20px; padding: 0; }"
                         "QPushButton#picture:focus { border-color: %1; }").arg(hx(t.accentText))
        + talq::settingsui::controlSheet(t));
    talq::searchclear::retint(m_find, t);
    talq::searchclear::retint(m_findFile, t);
    talq::tintTitleBar(this, t);
}

void ConversationInfoDialog::changeEvent(QEvent *e)
{
    QDialog::changeEvent(e);
    // ApplicationPaletteChange only — PaletteChange recurses via setStyleSheet.
    if (m_find && (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::ThemeChange)) {
        applyChrome();
        showIdentity();
        update();
    }
}

void ConversationInfoDialog::showEvent(QShowEvent *e)
{
    // QDialog::showEvent centres the dialog over its parent with whatever size it has at that
    // moment, so the size is chosen first. A spontaneous show (restored from minimised) changes
    // nothing.
    const bool first = !m_placed && !e->spontaneous();
    if (first)
        sizeForScreen();
    QDialog::showEvent(e);
    if (first) {
        m_placed = true;
        keepOnScreen();   // the centring only estimates the frame; this uses the real one
        // Queued: on Windows the screen change comes in the middle of the move (and of a DPI
        // change, whose own resize must land first); the slot reads the screen it is on then.
        if (QWindow *w = windowHandle())
            connect(w, &QWindow::screenChanged, this, [this]() { shrinkToScreen(); },
                    Qt::QueuedConnection);
    }
}

void ConversationInfoDialog::shrinkToScreen()
{
    // Opened at 859 px on a 1080p screen and dragged to a laptop with an 852 px work area, the
    // frame was ~898 px: the footer could not be put on screen wherever the dialog was dropped.
    // fitClientSize() with the current size as the wish can only shrink it, and leaves it alone
    // when it already fits, so a move to a taller screen changes nothing.
    QScreen *scr = screen();
    if (!scr)
        return;
    const QSize fitted = talq::screenfit::fitClientSize(size(), minimumSize(),
                                                        scr->availableGeometry(),
                                                        frameMarginsForFit());
    if (fitted != size())
        resize(fitted);
}

QScreen *ConversationInfoDialog::screenToFit() const
{
    // Where QDialog centres the dialog: on its parent window's screen. Before the first show
    // the dialog has no position of its own to ask.
    if (QWidget *p = parentWidget())
        if (QScreen *s = p->window()->screen())
            return s;
    return screen();
}

QMargins ConversationInfoDialog::frameMarginsForFit() const
{
    // The title bar and borders (~31 px on top at 200 % on Windows). The dialog's own once its
    // native window exists, which it does by showEvent; failing that, the parent window's,
    // which is on screen with the same kind of frame.
    if (const QWindow *w = windowHandle()) {
        const QMargins m = w->frameMargins();
        if (!m.isNull())
            return m;
    }
    if (QWidget *p = parentWidget())
        if (const QWindow *pw = p->window()->windowHandle())
            return pw->frameMargins();
    return QMargins();
}

void ConversationInfoDialog::sizeForScreen()
{
    QScreen *scr = screenToFit();
    if (!scr || !layout())
        return;
    resize(talq::screenfit::fitClientSize(QSize(800, 640), minimumSize(),
                                          scr->availableGeometry(), frameMarginsForFit()));
}

void ConversationInfoDialog::keepOnScreen()
{
    QScreen *scr = screenToFit();
    if (!scr)
        return;
    const QRect frame = frameGeometry();
    const QPoint to = talq::screenfit::keepFrameOnScreen(frame, scr->availableGeometry());
    if (to != frame.topLeft())
        move(to);
}

void ConversationInfoDialog::fetchRoomAvatar()
{
    // The dialog used to only draw the letter placeholder, so re-opening it never
    // showed the actual group picture. Fetch the current room avatar and display it.
    if (!m_api || m_token.isEmpty()) return;
    QNetworkReply *reply = m_api->getAbsoluteUrl(
        QStringLiteral("/ocs/v2.php/apps/spreed/api/v1/room/") + m_token
        + QStringLiteral("/avatar?v=") + QString::number(QDateTime::currentSecsSinceEpoch()));
    if (!reply) return;
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) return;
        const QByteArray bytes = reply->readAll();
        // A drawing is what the server makes for a chat without a picture of its own.
        m_hadPicture = !bytes.trimmed().startsWith('<');
        m_pictureRead = true;
        applyAvatarPixmap(decodePicture(bytes, 512));
    });
}

void ConversationInfoDialog::onChangeAvatar()
{
    const QString path = QFileDialog::getOpenFileName(
        this, tr("Choose a picture for this chat"), QString(),
        tr("Images (*.png *.jpg *.jpeg)"));
    if (!path.isEmpty()) sendPicture(path);
}

void ConversationInfoDialog::sendPicture(const QString &path)
{
    const QImage before = m_hadPicture ? m_picture : QImage();
    const bool known = m_pictureRead;      // not yet read, it cannot be put back
    say(tr("Sending the picture\u2026"));
    pictureBusy(true);
    m_api->setRoomAvatar(m_token, path, this, [this, path, before, known](bool ok, const QString &err) {
        pictureBusy(false);
        if (!ok) {
            // A file that is no picture will not be one the second time: another one then.
            const bool readable = QImageReader(path).canRead();
            fail(tr("The picture wasn't changed."), err, [this, path, readable]() { readable ? sendPicture(path) : onChangeAvatar(); });
            return;
        }
        m_hadPicture = true;
        m_pictureRead = true;
        QImageReader reader(path);
        reader.setAutoTransform(true);
        applyAvatarPixmap(reader.read());   // turned and cropped exactly as it was sent
        say(tr("The picture was changed."), false, known ? putBack(before) : nullptr);
        emit roomChanged();                // parent refreshes its avatar cache for this room
    });
}

void ConversationInfoDialog::removePicture()
{
    const QImage before = m_picture;
    say(tr("Removing the picture\u2026"));
    pictureBusy(true);
    m_api->deleteRoomAvatar(m_token, this, [this, before](bool ok, const QString &err) {
        pictureBusy(false);
        if (!ok) {
            fail(tr("The picture is still there."), err, [this]() { removePicture(); });
            return;
        }
        m_hadPicture = false;
        applyAvatarPixmap(QImage());
        fetchRoomAvatar();                 // what the server draws in its place
        say(tr("The picture was removed."), false, putBack(before));
        emit roomChanged();
    });
}

// Undo for the picture: the one that was there, from the copy this window holds, or none.
std::function<void()> ConversationInfoDialog::putBack(const QImage &before)
{
    if (before.isNull()) return [this]() { removePicture(); };
    return [this, before]() {
        const QString old = QDir(m_tempPictures.path()).filePath(QStringLiteral("before.png"));
        if (before.save(old, "PNG")) sendPicture(old);
        else                         fail(tr("The earlier picture couldn't be put back."), QString());
    };
}

void ConversationInfoDialog::pictureBusy(bool on)
{
    m_pictureOnItsWay = on;
    if (!on && m_closeAsked.isValid()) {                // the window waited for this
        QTimer::singleShot(0, this, [this]() {
            const bool well = m_status->property("role").toString() != QLatin1String("danger");
            m_closeAsked.invalidate();
            if (well) reject();
        });
    }
    m_avatarProgress->setVisible(on);
    m_changeAvatarBtn->setEnabled(!on);
    m_removeAvatarBtn->setEnabled(!on);
}

void ConversationInfoDialog::saveName(const std::function<void(bool)> &then)
{
    const auto finish = [then](bool ok) { if (then) then(ok); };
    if (!m_nameEdit) { finish(true); return; }
    const QString n = m_nameEdit->text().trimmed();
    if (n.isEmpty()) m_nameEdit->setText(m_name);          // a chat always has a name
    if (n.isEmpty() || n == m_name) { finish(true); return; }
    if (m_nameSaving.text == n && m_nameSaving.running) { m_nameSaving.waiting << finish; return; }
    m_nameSaving = { n, true, { finish } };
    say(tr("Saving the name\u2026"));
    m_api->setRoomName(m_token, n, this, [this, n, before = m_name](bool ok, const QString &err) {
        if (m_nameSaving.text != n) return;                // a later name is on its way
        const auto waiting = std::exchange(m_nameSaving, Saving()).waiting;
        if (ok) {
            m_name = n;
            showIdentity();
            say(tr("The name was saved."), false, [this, before]() { m_nameEdit->setText(before); saveName(); });
            emit roomChanged();
        } else {
            fail(tr("The name wasn't saved."), err, [this]() { saveName(); });
        }
        for (const auto &w : waiting) w(ok);
    });
}

void ConversationInfoDialog::saveDescription(const std::function<void(bool)> &then)
{
    const auto finish = [then](bool ok) { if (then) then(ok); };
    if (!m_descEdit || m_descEdit->toPlainText() == m_description) { finish(true); return; }
    const QString d = m_descEdit->toPlainText();
    if (d.size() > kLongestDescription) {
        fail(tr("The description wasn't saved."), tr("It is too long by %1 characters.").arg(d.size() - kLongestDescription));
        finish(false);
        return;
    }
    if (m_descSaving.text == d && m_descSaving.running) { m_descSaving.waiting << finish; return; }
    m_descSaving = { d, true, { finish } };
    say(tr("Saving the description\u2026"));
    m_api->setRoomDescription(m_token, d, this, [this, d, before = m_description](bool ok, const QString &err) {
        if (m_descSaving.text != d || !m_descSaving.running) return;
        const auto waiting = std::exchange(m_descSaving, Saving()).waiting;
        if (ok) {
            m_description = d;
            say(tr("The description was saved."), false,
                [this, before]() { m_descEdit->setPlainText(before); saveDescription(); });
            emit roomChanged();
        } else {
            fail(tr("The description wasn't saved."), err, [this]() { saveDescription(); });
        }
        for (const auto &w : waiting) w(ok);
    });
}

void ConversationInfoDialog::refreshParticipants()
{
    if (m_members.isEmpty()) {
        m_membersNote = tr("Loading members\u2026");
        showPeople();
    }
    const int seq = ++m_membersSeq;
    m_api->fetchRoomParticipants(m_token, this,
        [this, seq](bool ok, const QVector<RoomParticipant> &items) {
            if (seq != m_membersSeq) return;   // a newer reading is on its way
            if (ok) { populateParticipants(items); return; }
            if (const auto wanted = std::exchange(m_takeOut, nullptr)) wanted();
            if (!m_members.isEmpty()) return;  // what is shown is better than nothing
            // A channel keeps its member list from everyone but moderators
            // (the server answers 403), which is not a failure to load.
            m_membersNote = talq::isChannelRoom(m_talk25.attributes) && !m_amOwnerOrMod
                ? tr("Only moderators can see who is in a channel.")
                : QString();
            showPeople();
        });
}

void ConversationInfoDialog::populateParticipants(const QVector<RoomParticipant> &items)
{
    m_members = items;
    m_membersNote.clear();
    int groups = 0;
    for (const RoomParticipant &p : items)
        groups += p.actorType == QLatin1String("groups") || p.actorType == QLatin1String("circles");
    const int people = items.size() - groups;
    const QString who = people == 1 ? tr("1 person") : tr("%1 people").arg(people);
    m_memberCount->setText(!groups ? who : tr("%1, %2").arg(who, groups == 1 ? tr("1 group") : tr("%1 groups").arg(groups)));
    // Whoever runs the chat first, then by name.
    const auto rank = [](const RoomParticipant &p) {
        return p.participantType == RoomParticipant::Owner ? 0
             : p.participantType == RoomParticipant::Moderator
               || p.participantType == RoomParticipant::GuestModerator ? 1 : 2;
    };
    std::stable_sort(m_members.begin(), m_members.end(), [&](const RoomParticipant &a, const RoomParticipant &b) {
        if (rank(a) != rank(b)) return rank(a) < rank(b);
        return QString::localeAwareCompare(a.displayName.isEmpty() ? a.userId : a.displayName,
                                           b.displayName.isEmpty() ? b.userId : b.displayName) < 0;
    });
    showPeople();
    applyTalk25State();   // who may leave depends on who else runs it
    if (const auto wanted = m_takeOut) { m_takeOut = nullptr; wanted(); }

    // Declare the whole member list to the service. This is the only surface that works for a GROUP
    // room; the rows are written again when statusesChanged lands (setShiftStatus).
    if (m_shiftStatus) {
        QStringList uids;
        for (const RoomParticipant &rp : items)
            if (!rp.userId.isEmpty() && isPerson(rp.actorType)) uids << rp.userId;
        m_shiftStatus->observe(uids);
    }
}

bool ConversationInfoDialog::canManage(const RoomParticipant &p) const
{
    const bool isMe = !p.userId.isEmpty() && isPerson(p.actorType) && p.userId == m_api->davUser();
    return m_canAdd && !isMe && p.attendeeId != 0 && p.participantType != RoomParticipant::Owner;
}

void ConversationInfoDialog::showPeople()
{
    using Line = talq::LineList::Line;
    using Kind = talq::LineList::Kind;
    const QString query = m_find->text().trimmed();
    QVector<Line> lines;
    const auto text = [&lines](Kind kind, const QString &title) {
        Line l;
        l.kind = kind;
        l.title = title;
        lines << l;
    };

    for (const RoomParticipant &p : std::as_const(m_members)) {
        const QString name = p.displayName.isEmpty() ? (p.userId.isEmpty() ? tr("Guest") : p.userId) : p.displayName;
        if (!query.isEmpty() && !name.contains(query, Qt::CaseInsensitive)
            && !p.userId.contains(query, Qt::CaseInsensitive)) continue;
        Line l;
        const bool person = isPerson(p.actorType) && !p.userId.isEmpty();
        const bool group = p.actorType == QLatin1String("groups"), team = p.actorType == QLatin1String("circles");
        l.title = person && p.userId == m_api->davUser() ? tr("%1 (you)").arg(name) : name;
        l.sub = group ? tr("Group") : team ? tr("Team")
              : p.participantType == RoomParticipant::User ? QString() : roleLabel(p.participantType);   // the usual case says nothing
        // Being on shift is the expected case and says nothing; only the exceptions add a word.
        if (m_shiftStatus && person) {
            const talq::ShiftState st = m_shiftStatus->stateFor(p.userId);
            if (talq::shiftMarksExceptionInList(st)) {
                QString word = m_shiftStatus->labelFor(p.userId);
                if (word.isEmpty())
                    word = st == talq::ShiftState::OnBreak ? tr("On break")
                         : st == talq::ShiftState::OutOfOffice ? tr("Out of office") : tr("Outside hours");
                if (word == QLatin1String("OOO")) word = tr("Out of office");
                if (!l.sub.isEmpty()) l.sub += QStringLiteral("  \u00B7  ");
                l.sub += m_shiftStatus->withBreakEnd(p.userId, word);
                l.dim = (st == talq::ShiftState::OffShift || st == talq::ShiftState::OutOfOffice);
            }
        }
        l.picture = person ? p.userId : QString();
        l.glyph = group || team ? peopleGlyph() : QStringLiteral("\uE77B");
        l.id = p.userId;
        l.tip = person ? tr("Show %1's details").arg(name) : QString();
        l.menuTip = tr("Manage %1 (right arrow key)").arg(name);
        l.number = p.attendeeId;
        l.click = person;          // the person card; a guest or a group has none
        l.menu = canManage(p);
        lines << l;
    }
    if (!m_membersNote.isEmpty() && query.isEmpty()) text(Kind::Note, m_membersNote);
    if (m_members.isEmpty() && m_membersNote.isEmpty()) lines << retryLine(tr("The members couldn't be loaded"));

    if (!query.isEmpty()) {
        const bool any = !lines.isEmpty();
        if (!m_canAdd) {
            // While the members are not known, nothing can be said about who is among them.
            if (!any) text(Kind::Note, m_members.isEmpty() && !m_membersNote.isEmpty() ? m_membersNote : tr("Nobody here by that name."));
        } else {
            if (any) {
                Line here;
                here.kind = Kind::Heading;
                here.title = tr("In this chat");
                lines.prepend(here);
            }
            text(Kind::Heading, tr("Add to this chat"));
            const int before = lines.size();
            for (const NcUser &u : std::as_const(m_found)) {
                const bool here = std::any_of(m_members.cbegin(), m_members.cend(), [&u](const RoomParticipant &p) {
                    return p.userId == u.id && (p.actorType.isEmpty() ? QStringLiteral("users") : p.actorType) == u.source;
                });
                if (here) continue;
                Line l;
                const bool person = isPerson(u.source);
                l.title = u.displayName.isEmpty() ? u.id : u.displayName;
                l.sub = u.source == QLatin1String("groups") ? tr("Group: everyone in it is added")
                      : u.source == QLatin1String("circles") ? tr("Team: everyone in it is added") : u.id;
                l.picture = person ? u.id : QString();
                l.glyph = peopleGlyph();
                l.id = u.id;
                l.extra = u.source;
                l.tip = tr("Not in this chat yet");
                l.click = m_adding.isEmpty();      // one at a time
                const QString key = u.source + QLatin1Char('/') + u.id;
                l.action = m_adding == key ? tr("Adding\u2026") : m_failedAdd == key ? tr("Try again") : tr("Add");
                if (m_failedAdd == key) { l.sub = tr("Couldn't be added. %1").arg(m_failedWhy).trimmed(); l.bad = true; }
                lines << l;
            }
            if (lines.size() == before && m_foundFailed)
                lines << retryLine(tr("The search didn't work"), kRetrySearch);
            else if (lines.size() == before)
                text(Kind::Note, query.size() < 2 ? tr("Type one more letter to look for people.")
                                 : !m_foundNote.isEmpty() ? m_foundNote
                                 : any ? tr("Nobody else by that name.")
                                 : tr("Nobody by that name on this server. Check the spelling, or try the user name."));
        }
    }
    m_people->setLines(lines);
}

void ConversationInfoDialog::fetchPicture(const QString &userId)
{
    const QString path = talq::avatarpaths::userPath(userId, 128);
    if (path.isEmpty()) return;
    QNetworkReply *reply = m_api->getAbsoluteUrl(path, 20'000);
    if (!reply) return;
    connect(reply, &QNetworkReply::finished, this, [this, reply, userId]() {
        if (reply->error() == QNetworkReply::NoError)
            m_people->setPicture(userId, decodePicture(reply->readAll(), 128));
    });
    connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
}

bool ConversationInfoDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_descEdit && (event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut)) {
        m_descBox->setProperty("editing", event->type() == QEvent::FocusIn);
        m_descBox->style()->unpolish(m_descBox);
        m_descBox->style()->polish(m_descBox);
    }
    // The description is saved when it is left, like the name.
    if (watched == m_descEdit && event->type() == QEvent::FocusOut) {
        const auto reason = static_cast<QFocusEvent *>(event)->reason();
        if (reason != Qt::PopupFocusReason && reason != Qt::ActiveWindowFocusReason) saveDescription();
    }
    if (event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        // Esc takes back what was typed; only the next one closes the window.
        if (key == Qt::Key_Escape && watched == m_nameEdit && !m_nameSaving.running && m_nameEdit->text().trimmed() != m_name) {
            m_nameEdit->setText(m_name);
            return true;
        }
        if (key == Qt::Key_Escape && watched == m_descEdit && !m_descSaving.running && m_descEdit->toPlainText() != m_description) {
            m_descEdit->setPlainText(m_description);
            return true;
        }
        if (key == Qt::Key_Down && watched == m_find) { m_people->focusFirst(); return true; }
        if ((key == Qt::Key_Down || key == Qt::Key_Return || key == Qt::Key_Enter) && watched == m_findFile) {
            m_files->focusFirst();
            return true;
        }
        if ((key == Qt::Key_Return || key == Qt::Key_Enter) && watched == m_find) { enterInFind(); return true; }
    }
    return QDialog::eventFilter(watched, event);
}

void ConversationInfoDialog::viewPicture(const QString &title, const QString &path)
{
    if (!m_pictureViewer)
        m_pictureViewer = new ImageViewerDialog(m_api, nullptr, this);   // a child window: see the header
    m_pictureViewer->showPicture(title, path);
    m_pictureViewer->show();
    m_pictureViewer->raise();
    m_pictureViewer->activateWindow();
}

void ConversationInfoDialog::showRoomPicture()
{
    if (!m_api)
        return;
    const QString path = talq::avatarpaths::roomPath(m_token, QDateTime::currentSecsSinceEpoch());
    if (path.isEmpty())
        return;                          // not a real token: nothing to ask the server
    viewPicture(m_name, path);
}

void ConversationInfoDialog::setShiftStatus(ShiftStatusService *shiftStatus)
{
    if (m_shiftStatus == shiftStatus)
        return;
    m_shiftStatus = shiftStatus;
    if (!m_shiftStatus)
        return;
    // Without this the rows show whatever happened to be cached when the window opened.
    connect(m_shiftStatus, &ShiftStatusService::statusesChanged,
            this, &ConversationInfoDialog::showPeople, Qt::UniqueConnection);
}

void ConversationInfoDialog::memberMenu(qint64 attendeeId, const QPoint &onScreen)
{
    const auto it = std::find_if(m_members.cbegin(), m_members.cend(),
                                 [attendeeId](const RoomParticipant &p) { return p.attendeeId == attendeeId; });
    if (it == m_members.cend() || !canManage(*it)) return;
    const RoomParticipant who = *it;   // a copy: the list may be read again while the menu is open
    const QString name = who.displayName.isEmpty() ? who.userId : who.displayName;
    const bool many = who.actorType == QLatin1String("groups") || who.actorType == QLatin1String("circles");

    QMenu menu(this);
    menu.setFont(QApplication::font());
    QAction *promote = nullptr, *demote = nullptr;
    if (who.participantType == RoomParticipant::Moderator || who.participantType == RoomParticipant::GuestModerator)
        demote = menu.addAction(tr("Take the moderator role away"));
    else if (!many)
        promote = menu.addAction(tr("Make a moderator"));
    if (promote || demote) {
        // What the role is, where it is given.
        QAction *what = menu.addAction(tr("Moderators add and remove people and edit the chat"));
        what->setEnabled(false);
        menu.addSeparator();
    }
    QAction *remove = menu.addAction(tr("Remove from this chat"));
    QAction *picked = menu.exec(onScreen);
    if (!picked) return;

    if (picked == promote || picked == demote) {
        setModerator(attendeeId, name, picked == promote);
        return;
    }
    // Somebody who can simply be added again is not asked about: there is "Undo".
    const bool back = who.participantType == RoomParticipant::User && !who.userId.isEmpty() && !many;
    if (!back && !confirm(tr("Remove %1?").arg(name),
                 many ? tr("Everyone who is here only through it goes too.")
                      : tr("They stop getting this chat's messages. Added again, they are a plain member."), tr("Remove"))) return;
    const QString source = who.actorType.isEmpty() ? QStringLiteral("users") : who.actorType;
    removePerson(attendeeId, name, back ? std::function<void()>([this, id = who.userId, source, name]() {
        addPerson(id, source, name);
    }) : nullptr);
}

void ConversationInfoDialog::setModerator(qint64 attendeeId, const QString &name, bool on)
{
    say(on ? tr("Making %1 a moderator\u2026").arg(name) : tr("Taking the moderator role from %1\u2026").arg(name));
    const auto done = [this, attendeeId, name, on](bool ok, const QString &err) {
        if (!ok) {
            fail(on ? tr("%1 is not a moderator.").arg(name) : tr("%1 is still a moderator.").arg(name), err,
                 [this, attendeeId, name, on]() { setModerator(attendeeId, name, on); });
            return;
        }
        say(on ? tr("%1 is a moderator now.").arg(name) : tr("%1 is no longer a moderator.").arg(name), false,
            [this, attendeeId, name, on]() { setModerator(attendeeId, name, !on); });
        refreshParticipants();
        emit roomChanged();
    };
    if (on) m_api->promoteModerator(m_token, attendeeId, this, done);
    else    m_api->demoteModerator(m_token, attendeeId, this, done);
}

void ConversationInfoDialog::removePerson(qint64 attendeeId, const QString &name, const std::function<void()> &undo)
{
    say(tr("Removing %1\u2026").arg(name));
    m_api->removeRoomParticipant(m_token, attendeeId, this, [this, attendeeId, name, undo](bool ok, const QString &err) {
        if (!ok) {
            fail(tr("%1 is still here.").arg(name), err,
                 [this, attendeeId, name, undo]() { removePerson(attendeeId, name, undo); });
            return;
        }
        say(tr("%1 was removed.").arg(name), false, undo);
        refreshParticipants();
        emit roomChanged();
    });
}

// Undoes an add. The person can be removed only once the members, read again after the add, name them: they are
// read once more when they do not yet.
void ConversationInfoDialog::takeOut(const QString &id, const QString &source, const QString &name, bool again)
{
    for (const RoomParticipant &p : std::as_const(m_members))
        if (p.userId == id && (p.actorType.isEmpty() ? QStringLiteral("users") : p.actorType) == source) {
            removePerson(p.attendeeId, name, nullptr);
            return;
        }
    if (!again) {
        fail(tr("%1 is not in the list of members.").arg(name), QString(), [this, id, source, name]() { takeOut(id, source, name, true); });
        return;
    }
    say(tr("Removing %1\u2026").arg(name));
    m_takeOut = [this, id, source, name]() { takeOut(id, source, name, false); };
    refreshParticipants();
}

void ConversationInfoDialog::onFindChanged()
{
    // Any reply still in flight is for text that is no longer in the field, and what it found goes at once:
    // nobody may be added by a click under a field that no longer asks for them.
    ++m_addSearchSeq;
    m_addDebounce->stop();
    m_found.clear();
    m_failedAdd.clear();
    m_foundFailed = false;
    m_enterWaits = false;
    m_foundNote.clear();
    if (m_canAdd && m_find->text().trimmed().size() >= 2) {
        m_foundNote = tr("Looking for people\u2026");
        m_addDebounce->start();
    }
    showPeople();
    m_people->scrollToTop();
}

// Enter in the field adds when nobody here has that name and exactly one person could be added; with more, or for
// a group (everyone in it comes along), it goes to the list. Pressed too early it waits for the answer.
void ConversationInfoDialog::enterInFind()
{
    QVector<talq::LineList::Line> offers;
    bool here = false;
    for (const auto &l : m_people->lines()) {
        if (l.kind != talq::LineList::Kind::Entry || l.id == kRetry || l.id == kRetrySearch) continue;
        if (l.action.isEmpty()) here = true;
        else if (l.click)       offers << l;
    }
    if (here && !m_find->text().trimmed().isEmpty())
        m_people->focusFirst();          // somebody who is here was looked for: nobody is added by that
    else if (offers.isEmpty())
        m_enterWaits = m_canAdd && !m_foundNote.isEmpty();
    else if (offers.size() == 1 && isPerson(offers.first().extra))
        m_people->onClick(offers.first(), QRect());
    else
        m_people->focusFirst(true);
}

void ConversationInfoDialog::runAddSearch()
{
    const QString q = m_find->text().trimmed();
    const int seq = ++m_addSearchSeq;
    if (!m_canAdd || q.size() < 2) return;
    m_api->searchNcUsers(q, this,
        [this, seq, q](bool ok, const QVector<NcUser> &users) {
            showAddSearchResults(seq, q, ok, users);
        });
}

void ConversationInfoDialog::showAddSearchResults(int seq, const QString &query, bool ok,
                                                  const QVector<NcUser> &users)
{
    // A reply counts only for the newest search, and only while the field still holds what it searched for.
    if (seq != m_addSearchSeq || query != m_find->text().trimmed())
        return;
    m_found = users;
    m_foundNote.clear();
    m_foundFailed = !ok;
    showPeople();
    if (std::exchange(m_enterWaits, false)) enterInFind();   // pressed before the answer was here
}

bool ConversationInfoDialog::rowShown(const QString &id, const QString &source) const
{
    return std::any_of(m_people->lines().cbegin(), m_people->lines().cend(),
                       [&](const talq::LineList::Line &l) { return !l.action.isEmpty() && l.id == id && l.extra == source; });
}

void ConversationInfoDialog::addPerson(const QString &id, const QString &source, const QString &name)
{
    if (id.isEmpty() || !m_adding.isEmpty()) return;
    m_adding = source + QLatin1Char('/') + id;
    showPeople();
    say(rowShown(id, source) ? QString() : tr("Adding %1\u2026").arg(name));   // its row says it
    const QString queryAtClick = m_find->text();
    m_api->addRoomParticipant(m_token, id, this,
        [this, id, source, name, queryAtClick](bool ok, const QString &err) {
            onParticipantAdded(id, source, name, queryAtClick, ok, err);
        }, source);
}

void ConversationInfoDialog::onParticipantAdded(const QString &id, const QString &source, const QString &name,
                                                const QString &queryAtClick, bool ok, const QString &err)
{
    m_adding.clear();
    if (!ok) {
        // The query and the results stay, so the user can try again from where they were.
        m_failedAdd = source + QLatin1Char('/') + id;
        m_failedWhy = err;
        showPeople();
        if (rowShown(id, source)) say(QString());
        else fail(tr("%1 couldn't be added.").arg(name), err, [this, id, source, name]() { addPerson(id, source, name); });
        return;
    }
    refreshParticipants();
    say(tr("%1 was added.").arg(name), false, [this, id, source, name]() { takeOut(id, source, name, true); });
    // Ready for the next person. Only if the field still holds the search that found this one; if the
    // next name is being typed already, that text is the user's.
    if (m_find->text() == queryAtClick) m_find->clear();
    else                                showPeople();
    // The cursor goes back only from the list or from nowhere: taken from the name or the description it
    // would end that edit, which saves it half typed.
    QWidget *focus = focusWidget();
    if (m_pages->currentIndex() == Members && (!focus || focus == m_people))
        m_find->setFocus();
    emit roomChanged();
}

QString ConversationInfoDialog::leaveMeans() const
{
    return m_roomType == 1 ? tr("You stop getting its messages.")
                           : tr("You stop getting its messages. A moderator can add you again.");
}

void ConversationInfoDialog::onLeaveClicked()
{
    if (!confirm(tr("Leave \"%1\"?").arg(m_name), leaveMeans(), tr("Leave"))) return;
    say(tr("Leaving\u2026"));
    m_leaveBtn->setEnabled(false);
    m_api->leaveRoom(m_token, this,
        [this](bool ok, const QString &err) {
            if (!ok) {
                m_leaveBtn->setEnabled(true);
                fail(tr("You are still in this chat."), err);
                return;
            }
            m_gone = true;
            emit roomDeleted();
            accept();
        });
}

void ConversationInfoDialog::onClearHistoryClicked()
{
    if (!confirm(tr("Clear the history of \"%1\"?").arg(m_name),
                 tr("Every message in it is deleted, for everybody and on every device. This cannot be undone."),
                 tr("Clear history"))) return;
    say(tr("Clearing the history\u2026"));
    m_clearHistoryBtn->setEnabled(false);
    m_api->clearChatHistory(m_token, this, [this](bool ok, const QString &err) {
        if (!ok) {
            m_clearHistoryBtn->setEnabled(true);
            fail(tr("The history was not cleared."), err);
            return;
        }
        // The open conversation purges itself when the server's "history_cleared"
        // system message arrives via the poller (here and on every other device).
        m_clearHistoryBtn->setEnabled(true);
        say(tr("The history was cleared."));
        m_fileLines.clear();
        m_fileIds.clear();
        m_filesBefore = m_filesSince = 0;
        refreshSharedFiles();
    });
}

void ConversationInfoDialog::onDeleteClicked()
{
    if (!confirm(tr("Delete \"%1\"?").arg(m_name),
                 tr("The chat, all its messages and its calls are deleted for everybody. This cannot be undone."),
                 tr("Delete"))) return;
    say(tr("Deleting\u2026"));
    m_deleteBtn->setEnabled(false);
    m_api->deleteRoom(m_token, this,
        [this](bool ok, const QString &err) {
            if (!ok) {
                m_deleteBtn->setEnabled(true);
                fail(tr("The chat was not deleted."), err);
                return;
            }
            m_gone = true;
            emit roomDeleted();
            accept();
        });
}

// \u2500\u2500\u2500 Bots \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500

void ConversationInfoDialog::refreshBots()
{
    const auto note = [this](const QString &text) {
        auto *l = new QLabel(text, m_botsContainer);
        l->setProperty("role", "rowDesc");
        l->setContentsMargins(0, 8, 0, 8);
        m_botsLayout->addWidget(l);
    };
    if (m_botsLayout->isEmpty()) note(tr("Loading bots\u2026"));   // read again, the rows stay until the answer
    // A newer reading makes this one's answer void.
    const int seq = ++m_botsRefreshSeq;
    m_api->fetchEnabledBots(m_token, this,
        [this, seq, note](bool ok, const QVector<BotInfo> &bots) {
            if (seq != m_botsRefreshSeq) return;
            // Written again, the switch that had the focus gets it back.
            const QVariant had = focusWidget() ? focusWidget()->property("bot") : QVariant();
            if (had.isValid()) m_pages->setFocus();
            clearRows(m_botsLayout);
            if (!ok) {
                auto *again = new QPushButton(tr("Try again"));
                again->setAutoDefault(false);
                again->setProperty("variant", "default");
                again->setCursor(Qt::PointingHandCursor);
                connect(again, &QPushButton::clicked, this, [this]() { clearRows(m_botsLayout); refreshBots(); });
                m_botsLayout->addWidget(new talq::settingsui::Row(tr("The bots couldn't be loaded"),
                                                                 tr("The server did not answer as expected."), again));
                return;
            }
            m_botsHere.clear();
            for (const BotInfo &b : bots) { m_botsHere.insert(b.id); populateBotRow(b); }
            if (bots.isEmpty()) note(tr("No bots in this chat."));
            QWidget *before = m_navButtons[Leave];   // Tab: the bots from the top, then "Add another bot"
            for (auto *sw : m_botsContainer->findChildren<QCheckBox *>()) {
                if (sw->isHidden() || !m_botsLayout->parentWidget()->isAncestorOf(sw)) continue;
                QWidget::setTabOrder(before, sw);
                before = sw;
                if (had.isValid() && sw->property("bot") == had) sw->setFocus(Qt::OtherFocusReason);
            }
            if (m_addBotLink->isChecked()) loadServerBots();
        });
}

// ─── Shared files ─────────────────────────────────────────

// The files are read from the chat itself, a page of messages at a time. One request goes back through a few
// pages by itself until it finds something new; "Look further back" goes on from there.
void ConversationInfoDialog::refreshSharedFiles(int pages)
{
    m_fileState = FileState::Reading;
    showFiles();

    QUrlQuery params;
    params.addQueryItem("lookIntoFuture", "0");
    params.addQueryItem("limit", "200");
    // Browsing the shared files must NOT mark the conversation read — the
    // NC server marks read by default when setReadMarker is absent on a /chat GET.
    params.addQueryItem("setReadMarker", "0");
    if (m_filesBefore > 0) params.addQueryItem("lastKnownMessageId", QString::number(m_filesBefore));

    QPointer<ConversationInfoDialog> guard(this);
    m_api->getArray("apps/spreed/api/v1/chat/" + m_token, params,
        [guard, this, pages](bool ok, const QJsonArray &data, int status) {
        if (!guard) return;
        // 304: nothing before this, the beginning of the chat.
        const bool beginning = status == 304 || (ok && data.isEmpty());
        if (!ok && !beginning) {
            m_fileState = FileState::Failed;
            showFiles();
            return;
        }
        const int had = m_fileLines.size();
        const qint64 wasBefore = m_filesBefore;
        for (const QJsonValue &mv : data) {
            const QJsonObject message = mv.toObject();
            const qint64 when = message.value("timestamp").toVariant().toLongLong();
            const qint64 messageId = message.value("id").toVariant().toLongLong();
            if (messageId > 0 && (m_filesBefore == 0 || messageId < m_filesBefore)) {
                m_filesBefore = messageId;
                m_filesSince = when;
            }
            const QJsonObject mp = message.value("messageParameters").toObject();
            for (auto it = mp.begin(); it != mp.end(); ++it) {
                const QJsonObject f = it.value().toObject();
                if (f.value("type").toString() != "file") continue;
                const QString id = f.value("id").toVariant().toString();
                if (!id.isEmpty() && m_fileIds.contains(id)) continue;
                if (!id.isEmpty()) m_fileIds.insert(id);
                talq::LineList::Line l;
                l.title = f.value("name").toString();
                if (l.title.isEmpty()) continue;
                const QString mime = f.value("mimetype").toString();
                const bool picture = mime.startsWith("image/");
                l.glyph = picture                   ? QStringLiteral("\uE8B9")
                        : mime.startsWith("video/") ? QStringLiteral("\uE714")
                        : mime.startsWith("audio/") ? QStringLiteral("\uE8D6") : QStringLiteral("\uE8A5");
                QStringList parts;
                parts << message.value("actorDisplayName").toString() << PainterTheme::formatRelativeTime(when);
                if (const qint64 size = f.value("size").toVariant().toLongLong(); size > 0)
                    parts << QLocale().formattedDataSize(size, 0, QLocale::DataSizeTraditionalFormat);
                parts.removeAll(QString());
                l.sub = parts.join(QStringLiteral("  \u00B7  "));
                l.id = f.value("link").toString();
                if (picture) l.number = id.toLongLong();   // shown here; anything else opens in the browser
                l.click = l.number > 0 || isWebAddress(l.id);
                l.tip = l.number > 0 ? tr("View %1").arg(l.title) : l.click ? tr("Open %1 in the browser").arg(l.title) : QString();
                m_fileLines << l;
            }
        }
        // An answer that goes no further back ends it too, whatever the server means by it.
        if (beginning || m_filesBefore == wasBefore) m_fileState = FileState::All;
        else if (m_fileLines.size() == had && pages > 1) { refreshSharedFiles(pages - 1); return; }
        else m_fileState = FileState::More;
        showFiles();
    });
}

void ConversationInfoDialog::showFiles()
{
    using Line = talq::LineList::Line;
    const QString query = m_findFile->text().trimmed();
    QVector<Line> lines;
    for (const Line &l : std::as_const(m_fileLines))
        if (query.isEmpty() || l.title.contains(query, Qt::CaseInsensitive) || l.sub.contains(query, Qt::CaseInsensitive))
            lines << l;
    const QString since = m_filesSince > 0 ? QDateTime::fromSecsSinceEpoch(m_filesSince).toString(QStringLiteral("d MMMM yyyy")) : QString();
    const bool none = lines.isEmpty();
    const QString nothing = query.isEmpty() ? tr("Nothing shared") : tr("No file with that name");

    if (m_fileState == FileState::All) {
        if (none) {
            Line l;
            l.kind = talq::LineList::Kind::Note;
            l.title = query.isEmpty() ? tr("Nothing has been shared in this chat.") : tr("No file with that name in this chat.");
            lines << l;
        }
    } else {
        // One row for all that can still come, always with the same id: the keyboard stays on it.
        Line l;
        l.id = kFurther;
        l.glyph = QStringLiteral("\uE81C");
        l.title = none && !since.isEmpty() ? tr("%1 since %2").arg(nothing, since) : tr("Older files");
        l.sub = !none && !since.isEmpty() ? tr("Looked back to %1").arg(since) : QString();
        l.click = m_fileState != FileState::Reading;
        l.action = m_fileState == FileState::Failed ? tr("Try again") : tr("Look further back");
        if (m_fileState == FileState::Reading) {
            l.title = m_fileLines.isEmpty() && since.isEmpty() ? tr("Loading files\u2026") : l.title;
            l.action = since.isEmpty() ? QString() : tr("Looking\u2026");
        } else if (m_fileState == FileState::Failed) {
            if (m_fileLines.isEmpty()) l.title = tr("The files couldn't be loaded");
            l.sub = tr("The server did not answer as expected.");
            l.bad = true;
        }
        lines << l;
    }
    m_files->setLines(lines);
}

void ConversationInfoDialog::populateBotRow(const BotInfo &bot)
{
    const bool errored = (bot.state == 3);
    m_botsLayout->addWidget(botRow(bot, bot.isEnabled() || errored,
        errored && !bot.errorMessage.isEmpty() ? tr("Not working: %1").arg(bot.errorMessage) : bot.description));
}

// A bot and its switch. Any moderator can turn one on (no admin needed) unless it was installed with --no-setup.
QWidget *ConversationInfoDialog::botRow(const BotInfo &bot, bool on, const QString &about)
{
    talq::settingsui::Switch *sw = nullptr;
    if (m_amOwnerOrMod) {
        sw = new talq::settingsui::Switch;
        sw->setChecked(on);
        sw->setProperty("bot", bot.id);
        connect(sw, &QCheckBox::clicked, this, [this, sw, id = bot.id, name = bot.name](bool now) {
            // One at a time; the rows are written again when the server has answered.
            if (m_botsBusy) { sw->setChecked(!now); say(tr("One moment, the other bot is still being changed.")); return; }
            m_botsBusy = true;
            switchBot(id, name, now);
        });
    }
    return new talq::settingsui::Row(bot.name, sw || on ? about : about.isEmpty() ? tr("Off") : tr("Off. %1").arg(about), sw);
}

void ConversationInfoDialog::switchBot(int botId, const QString &name, bool on)
{
    say(on ? tr("Turning %1 on\u2026").arg(name) : tr("Turning %1 off\u2026").arg(name));
    m_api->setBotEnabled(m_token, botId, on, this, [this, botId, name, on](bool ok, int httpStatus) {
        m_botsBusy = false;
        if (ok && m_botNumber->text().toInt() == botId) m_botNumber->clear();   // a refused one stays to be corrected
        const auto same = [this, botId, name, on]() { switchBot(botId, name, on); };
        if (ok)
            say(on ? tr("%1 is on.").arg(name) : tr("%1 is off.").arg(name), false,
                [this, botId, name, on]() { switchBot(botId, name, !on); });
        else if (on && (httpStatus == 400 || httpStatus == 403))
            fail(tr("%1 was not turned on.").arg(name), tr("Only the server's administrator can do that."));
        else if (httpStatus == 404)
            fail(on ? tr("%1 was not turned on.").arg(name) : tr("%1 was not turned off.").arg(name), tr("This server has no such bot."));
        else
            fail(on ? tr("%1 was not turned on.").arg(name) : tr("%1 is still on.").arg(name),
                 httpStatus ? tr("The server refused it.") : tr("The server does not answer."), same);
        refreshBots();   // also after a refusal: the switch goes back to what is true
    });
}

void ConversationInfoDialog::clearRows(QVBoxLayout *rows)
{
    while (auto *item = rows->takeAt(0)) {
        if (auto *w = item->widget()) { w->hide(); w->deleteLater(); }
        delete item;
    }
}

void ConversationInfoDialog::loadServerBots()
{
    const auto note = [this](const QString &text) {
        clearRows(m_serverBots);
        auto *l = new QLabel(text);
        l->setProperty("role", "rowDesc");
        l->setWordWrap(true);
        l->setContentsMargins(0, 8, 0, 8);
        m_serverBots->addWidget(l);
    };
    if (m_serverBots->isEmpty()) note(tr("Looking for the server's other bots\u2026"));
    m_api->fetchAllBots(this, [this, note](bool ok, const QVector<BotInfo> &bots) {
        const bool others = std::any_of(bots.cbegin(), bots.cend(), [this](const BotInfo &b) { return !m_botsHere.contains(b.id); });
        if (!ok || !others) {
            note(ok && !bots.isEmpty() ? tr("Every bot of this server is in the list above.")
                 : ok ? tr("This server has no other bots.")
                      : tr("The server did not list its other bots; usually only its administrator sees them. With a bot's number you can add it here."));
            return;
        }
        clearRows(m_serverBots);
        for (const BotInfo &b : bots) {
            if (m_botsHere.contains(b.id)) continue;
            m_serverBots->addWidget(botRow(b, false, b.description));
        }
    });
}

void ConversationInfoDialog::setSipInfo(int sipEnabled, const QString &pin)
{
    if (!m_sipLabel) return;
    if (sipEnabled == 0) {              // no SIP on this room -- show nothing
        m_sipLabel->setVisible(false);
        return;
    }
    // sipEnabled == 2 means dial-in without a per-user PIN, so a PIN line
    // there would be a lie. Selectable text rather than a button: the useful
    // action is reading the code out to somebody on another phone.
    m_sipLabel->setText(pin.isEmpty() || sipEnabled == 2
        ? tr("You can dial in to this chat by phone.")
        : tr("You can dial in by phone. Your PIN is %1.").arg(pin));
    m_sipLabel->setVisible(true);
}

// ─── Talk 25 ─────────────────────────────────────────────────────────────

void ConversationInfoDialog::setTalk25State(const Talk25State &state)
{
    m_talk25 = state;
    applyTalk25State();
}

void ConversationInfoDialog::applyTalk25State()
{
    const int attrs = m_talk25.attributes;
    const talq::RoomKind kind = talq::roomKind(attrs);

    // What kind of room this is, in the words of what changes for the reader.
    QString kindText;
    switch (kind) {
    case talq::RoomKind::Channel:
        kindText = tr("This is a channel. Only moderators can post here. Calls are "
                      "turned off, and only moderators see the member list.");
        break;
    case talq::RoomKind::Announcement:
        kindText = tr("This is an announcement. Only moderators can post here. "
                      "Members cannot leave it, calls are turned off, and everyone "
                      "is notified of every message by default.");
        break;
    case talq::RoomKind::Classified:
        kindText = tr("This is a classified chat. Guests, phone dial-in, "
                      "recordings and bots are turned off, and message text stays "
                      "out of lists and notifications.");
        break;
    case talq::RoomKind::Plain:
        break;
    }
    m_kindLabel->setText(kindText);
    m_kindLabel->setVisible(!kindText.isEmpty());

    // Preserve: the owner's switch. Shown whenever the server offers it, not
    // only once the room is preserved, so there is a way to turn it ON.
    const bool preserved = talq::isPreservedRoom(attrs);
    const bool isOwner = (m_myType == RoomParticipant::Owner);
    const bool showPreserve = m_talk25.canPreserve && isOwner && m_roomType != 1;
    {
        const QSignalBlocker block(m_preserveCheck);
        m_preserveCheck->setChecked(preserved);
    }
    m_preserveRow->setVisible(showPreserve);
    if (!showPreserve && preserved) {
        // Not the owner, but the greyed-out Delete still needs its reason.
        m_preserveHint->setText(
            tr("This chat is preserved: it cannot be deleted and its chat "
               "history cannot be cleared."));
        m_preserveHint->setVisible(true);
    } else {
        m_preserveHint->setVisible(false);
    }

    // Classified auto-deletion. Say it plainly: this is the one thing in Talk 25
    // that can remove a conversation nobody asked to remove.
    const bool queued = (m_talk25.objectType == QLatin1String("classified"));
    const bool kept = (m_talk25.objectType == QLatin1String("classified_persist"));
    QString keepText;
    if (queued && m_talk25.classifiedDeleteAt > 0) {
        const QString when = QLocale().toString(
            QDateTime::fromSecsSinceEpoch(m_talk25.classifiedDeleteAt).date(),
            QLocale::LongFormat);
        keepText = tr("A call has taken place here, so this chat is queued for "
                      "automatic deletion: from about %1, unless someone writes in it "
                      "before then. A moderator can keep it for good.").arg(when);
    } else if (queued) {
        keepText = tr("A call has taken place here, so this chat is queued for "
                      "automatic deletion after a period without activity. A moderator "
                      "can keep it for good.");
    } else if (kept) {
        keepText = tr("A moderator has kept this chat. It will not be deleted "
                      "automatically.");
    } else if (kind == talq::RoomKind::Classified && m_talk25.classifiedRetentionDays > 0) {
        keepText = tr("Once a call has ended here, this chat is deleted "
                      "automatically after %n day(s) without activity, unless a "
                      "moderator keeps it.", nullptr, m_talk25.classifiedRetentionDays);
    }
    m_keepLabel->setProperty("role", queued ? "danger" : "secondary");
    m_keepLabel->style()->unpolish(m_keepLabel);
    m_keepLabel->style()->polish(m_keepLabel);
    m_keepLabel->setText(keepText);
    m_keepLabel->setVisible(!keepText.isEmpty());
    m_keepBtn->setVisible(queued && m_talk25.canKeep && m_amOwnerOrMod);
    m_keepRow->setVisible(!keepText.isEmpty());

    m_kindBox->setVisible(!kindText.isEmpty() || (preserved && !showPreserve) || !keepText.isEmpty());

    // Leave: the server has said whether it will accept it. A refused action says why in its own line.
    const talq::LeaveBlock stay = talq::leaveBlock(attrs, m_talk25.canLeave);
    // The server keeps the last moderator of a chat with others in it.
    const int running = int(std::count_if(m_members.cbegin(), m_members.cend(), [](const RoomParticipant &p) {
        return p.participantType == RoomParticipant::Owner || p.participantType == RoomParticipant::Moderator; }));
    const bool last = m_amOwnerOrMod && m_roomType != 1 && m_members.size() > 1 && running == 1;
    m_leaveBtn->setEnabled(stay == talq::LeaveBlock::None && !last);
    m_leaveRow->setDesc(last && stay == talq::LeaveBlock::None
                            ? tr("You are its only moderator. Make somebody else a moderator first.")
                        : stay == talq::LeaveBlock::Announcement
                            ? tr("An announcement cannot be left. Ask a moderator to remove you.")
                        : stay == talq::LeaveBlock::Refused
                            ? m_roomType == kNoteToSelf ? tr("These are your own notes: there is nobody to leave.") : tr("This chat cannot be left.")
                            : leaveMeans());

    // Delete and Clear history. Only the PRESERVED case is acted on: the
    // server's bare canDeleteConversation=false also covers rooms where TalQ has
    // always offered Delete (a one-to-one), and removing that is not this change.
    const bool blocked = (talq::deleteBlock(attrs, m_talk25.canDelete)
                          == talq::DeleteBlock::Preserved);
    m_deleteBtn->setEnabled(!blocked);
    m_deleteRow->setDesc(blocked
        ? m_myType == RoomParticipant::Owner ? tr("Turn off \"Preserve this chat\" first.") : tr("This chat is preserved.")
        : tr("The chat, its messages and its calls are gone. This cannot be undone."));
    m_clearHistoryBtn->setEnabled(!blocked);
    m_clearRow->setDesc(blocked
        ? (m_myType == RoomParticipant::Owner ? tr("Turn off \"Preserve this chat\" first.") : tr("This chat is preserved."))
        : tr("All its messages are deleted, on every device. The chat stays. This cannot be undone."));

    // Something that will remove the chat is what to see first.
    if (queued && !m_keepSeen) { m_keepSeen = true; openPage(About); }
}

namespace {
// Talk's refusal codes are machine words, never user text (CLAUDE.md, ApiClient).
QString talk25ErrorText(const QString &code)
{
    if (code == QLatin1String("permissions"))
        return QObject::tr("Only the owner can do that.");
    if (code == QLatin1String("preserved"))
        return QObject::tr("This chat is preserved.");
    if (code == QLatin1String("object-type"))
        return QObject::tr("This chat is not queued for deletion, so there is "
                           "nothing to keep.");
    return code.isEmpty() ? QObject::tr("The server does not answer.") : QObject::tr("The server refused it.");
}
} // namespace

void ConversationInfoDialog::onPreserveToggled(bool checked)
{
    // The box has already flipped under the click. Hold it still until the
    // server answers, then settle on what is TRUE rather than what was asked.
    // (It is not disabled for that: Qt would move the focus to the next button, which clears the history.)
    if (m_preserving) { m_preserveCheck->setChecked(!checked); return; }
    m_preserving = true;
    say(checked ? tr("Preserving…") : tr("Turning preserve off…"));
    m_api->setRoomPreserved(m_token, checked, this,
        [this, checked](bool ok, int, const QString &code) {
            m_preserving = false;
            if (!ok) {
                fail(checked ? tr("The chat is not preserved.") : tr("The chat is still preserved."), talk25ErrorText(code),
                     [this, checked]() { onPreserveToggled(checked); });
                applyTalk25State();   // back to what the server still says
                return;
            }
            if (checked) m_talk25.attributes |= talq::AttributePreserve;
            else         m_talk25.attributes &= ~talq::AttributePreserve;
            say(checked ? tr("Preserved.") : tr("No longer preserved."));
            applyTalk25State();
            emit roomChanged();   // the list re-reads the room
        });
}

void ConversationInfoDialog::onKeepClicked()
{
    m_keepBtn->setEnabled(false);
    say(tr("Keeping this chat…"));
    m_api->keepClassifiedRoom(m_token, this,
        [this](bool ok, const QString &code) {
            m_keepBtn->setEnabled(true);
            if (!ok) {
                fail(tr("The chat may still be deleted automatically."), talk25ErrorText(code), [this]() { onKeepClicked(); });
                return;
            }
            m_talk25.objectType = QStringLiteral("classified_persist");
            say(tr("Kept. It will not be deleted automatically."));
            applyTalk25State();
            emit roomChanged();
        });
}
