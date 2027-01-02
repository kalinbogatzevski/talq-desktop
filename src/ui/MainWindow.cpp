#include "MainWindow.h"
#include "core/TooltipText.h"
#include "core/InstanceProfile.h"
#include "core/Organisation.h"
#include "CallWindow.h"
#include "IncomingCallCard.h"
#include "core/CallHistory.h"
#include "core/CallLog.h"
#include "core/FolderLogic.h"
#include "ui/CallsList.h"
#include "core/StickerStore.h"
#include "SettingsDialog.h"
#include "CodenameBlurb.h"
#include "CodenameAboutDialog.h"
#include "core/Version.h"
#include "LoginWidget.h"
#include "ui/AddAccountDialog.h"
#include "core/Accounts.h"
#include "core/BackgroundAccounts.h"
#include "ComposerWidget.h"
#include "SelectionBarWidget.h"
#include "ConversationPickerDialog.h"
#include "StickerPreview.h"
#include "ScheduledMessagesDialog.h"
#include "ImageClipboard.h"
#include "ImageViewerDialog.h"
#include "core/AudioPlayer.h"
#include "core/PollCardService.h"
#include "core/VideoPlayer.h"
#include "ui/VideoSurface.h"
#include "core/GeoLocation.h"
#include "core/ImageCopyLogic.h"
#include "core/LocalFileName.h"
#include "core/MarkdownHtml.h"
#include "core/ScheduleFailurePolicy.h"
#include "core/TalkRefusalPolicy.h"
#include "core/UpdateInstallGatePolicy.h"
#include "core/TopicOpenPolicy.h"
#include "core/UnreadToggleLogic.h"
#include "core/VoiceRecorder.h"
#include "ui/HomeScene.h"
#include "core/ConversationKind.h"
#include <QImageReader>
#include <QBuffer>
#include <QMouseEvent>
#include <utility>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QSaveFile>
#include "ConversationInfoDialog.h"
#include "NewChatDialog.h"
#include "PollDialog.h"
#include "ReportDialog.h"
#include "SubscribedTopicsDialog.h"
#include "ChatSummaryDialog.h"
#include "BreakoutRoomsDialog.h"
#include "TopicTabBar.h"
#include "UpcomingRemindersDialog.h"
#include "painter/ChatPainter.h"
#include "painter/SidebarPainter.h"
#include "painter/HeaderPainter.h"
#include "core/TopicTitle.h"
#include "core/TopicView.h"
#include "core/FolderIcons.h"
#include "ui/ElidedLabel.h"
#include "ui/AccountStrip.h"
#include "ui/AccountTabs.h"
#include "ui/FolderStrip.h"
#include "ui/ListFade.h"
#include "ui/TopicListPanel.h"
#include "ui/TopicMenu.h"
#include <QVariantAnimation>
#include "painter/PainterTheme.h"
#include "painter/BodyHtml.h"
#include "core/ApiClient.h"
#include "core/AvatarPaths.h"
#include "core/SearchHit.h"
#include "core/AuthManager.h"
#include "core/RoomParticipant.h"
#include "core/Talk25Rooms.h"
#include "core/FolderStore.h"
#include "core/FolderSyncController.h"
#include "core/FolderSyncUiLogic.h"
#include "core/SettingsSyncController.h"
#include "core/SettingsSyncNative.h"
#include "core/DebugLogSender.h"
#include "core/SidebarGroupModeLogic.h"
#include "core/TalkToken.h"
#include "core/ServerCapabilities.h"
#include "core/ShutdownWatchdog.h"
#include "core/NotificationManager.h"
#include "core/ChatSoundLogic.h"
#include "core/PushClient.h"
#include "core/SignalingClient.h"
#include "core/CallManager.h"
#include "core/Diagnostics.h"
#include "core/EntryController.h"
#include "core/EncodeTier.h"
#include "core/UserStatusManager.h"
#include "ui/StatusPopover.h"
#include "ui/AppStyle.h"
#include "ui/SearchFieldClear.h"
#include "ui/WindowOnScreen.h"
#include "ui/FlowLayout.h"
#include "core/DebugMonitor.h"
#include "core/AppSettings.h"
#include "core/MediaDeviceManager.h"
#include "core/UpdateChecker.h"
#include "core/UpdateLog.h"
#include <gst/gst.h>
#include "models/ConversationListModel.h"
#include "models/MessageListModel.h"
#include "models/ThreadListModel.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QFrame>
#include <QCloseEvent>
#include <QShowEvent>
#include <QScreen>
#include <QMenu>
#include <QActionGroup>
#include <QInputDialog>
#include <QJsonArray>
#include "core/ConnectionHealthPolicy.h"
#include "core/AlertEscalationPolicy.h"
#include "core/WebSocketProxy.h"
#include "core/CtiService.h"
#include "core/ShiftStatusService.h"
#include "ui/PersonCardPopup.h"

#include <QDesktopServices>
#include <QDialog>
#include <QClipboard>
#include <QRegularExpression>
#include <QToolTip>
#include <QWidgetAction>
#include <QMessageBox>
#include <algorithm>
#include <QNetworkReply>
#include <QLabel>
#include <QFontMetrics>
#include <QHideEvent>
#include <QListWidget>
#include <QLineEdit>
#include <QUrl>
#include <QTextBrowser>
#include <QTextDocument>
#include <QDateTimeEdit>
#include <QDialogButtonBox>
#include <QFile>
#include <QResizeEvent>
#include <QKeyEvent>
#include <QScrollArea>
#include <QStyle>
#include <QProgressBar>
#include <QProcess>
#include "ui/InterfaceZoom.h"
#include <QSessionManager>

#ifdef Q_OS_WIN
#include <windows.h>
#include <wtsapi32.h>
#include <dwmapi.h>
#endif

#include <optional>

// The persisted sidebar grouping numbers live in SidebarGroupModeLogic.h as plain ints (so the
// decision is testable without the painter). They are written to the registry, so they and the
// painter's enum must stay the same numbers.
static_assert(talq::kSidebarGroupNone == SidebarPainter::GroupNone
              && talq::kSidebarGroupTags == SidebarPainter::GroupTags
              && talq::kSidebarGroupFolders == SidebarPainter::GroupFolders,
              "Sidebar/groupMode values must match SidebarPainter::GroupMode");

// The Unread button's shortcut (#190). Checked free against every QShortcut, QAction and key
// handler in the app when it was added; the button's tooltip shows the same sequence.
static const char kUnreadViewKeys[] = "Ctrl+Shift+U";

// A message's body as plain text, substituting a file placeholder when empty.
//
// "messageText" in these maps is the model's STORED HTML (ChatPainter hands
// over MessageLayout::bodyHtml = MessageTextRole = Message::message): the
// user's text HTML-escaped, with the markdown rendered on top. So it goes
// through talq::plainTextFromBodyHtml -- the one recipe for "what the chat
// shows" -- and never through a tag-stripping regex, which left "&lt;", "&amp;"
// and "&quot;" in the clipboard (exactly the characters code is made of), or
// through setHtml() alone, which collapsed every newline outside a code block.
//
// That holds for EVERY row: an unsent temp row's text is rendered through the
// same pipeline (MessageListModel::tempMessageFor -> Message::renderBodyHtml),
// so there is no raw-text case to branch on here.
static QString plainBodyText(const QVariantMap &msg)
{
    QString body = talq::trimBlankEdges(talq::plainTextFromBodyHtml(
        talq::geoLinkAsAddress(msg.value("messageText").toString())));
    if (body.isEmpty() && msg.value("hasFile").toBool())
        body = QStringLiteral("[File: %1]").arg(msg.value("fileName").toString());
    return body;
}

// The one-line text the reply bar shows for the message being replied to.
//
// Its input is the stored HTML (see plainBodyText), its output is PLAIN text:
// ComposerWidget::showReplyBar puts it in a RichText label and escapes it
// exactly once, so it must arrive decoded. It used to arrive tag-stripped but
// still escaped, and was escaped a second time: a message saying "a < b" put
// "a &amp;lt; b" in the label, which shows as "a &lt; b". Both reply entry
// points -- the context menu and the hover button -- come through here so they
// cannot disagree.
static QString replyPreviewFromBodyHtml(const QString &bodyHtml)
{
    QString plain = talq::plainTextFromBodyHtml(talq::geoLinkDropped(bodyHtml));
    if (plain.length() > 60) plain = plain.left(60) + QStringLiteral("...");
    return plain;
}

// The bar over the composer for a reply to `msgId`: a sticker with its picture and name, anything else as one line of text.
static void showReplyBarFor(ComposerWidget *composer, const MessageListModel *messages, int msgId,
                            const QString &author, const QString &bodyHtml)
{
    auto &store = talq::stickers::Store::instance();
    for (int i = 0; messages && i < messages->rowCount(); ++i) {
        const QModelIndex idx = messages->index(i);
        if (messages->data(idx, MessageListModel::IdRole).toInt() != msgId) continue;
        const QString key = store.keyForMessage(messages->data(idx, MessageListModel::ReferenceIdRole).toString(),
                                                talq::plainTextFromBodyHtml(bodyHtml));
        if (const auto *s = store.find(key)) {
            composer->showReplyBar(author, s->name, key);
            return;
        }
        break;
    }
    composer->showReplyBar(author, replyPreviewFromBodyHtml(bodyHtml));
}

// Forward ONE message to ONE conversation. The single implementation.
//
// There are two ways to forward -- the selection bar and the right-click menu --
// and they used to be independent copies of this logic. When the selection-bar
// copy was fixed in 0.68.1 to stop flattening the body, the menu copy silently
// kept the bug, so the fix appeared to do nothing for anyone who forwards the
// way most people do. That is the entire reason this is a function: a third
// entry point should be unable to reintroduce the defect by construction.
void MainWindow::forwardOneMessage(const QVariantMap &msg, const QString &targetToken)
{
    if (targetToken.isEmpty()) return;

    // An attachment needs a real file message in the target room. The model
    // re-shares only when the reader may share; otherwise it downloads and
    // uploads a new copy with the original caption.
    const QString fwdPath = msg.value("filePath").toString();
    if (msg.value("hasFile").toBool()) {
        m_messages->forwardAttachment(msg.value("fileId").toInt(), fwdPath,
            msg.value("fileName").toString(),
            m_messages->fileCaptionFor(msg.value("messageId").toInt()),
            msg.value("filePermissions").toInt(), targetToken);
        return;
    }

    if (const QString sticker = msg.value("sticker").toString(); !sticker.isEmpty()) {
        m_messages->forwardSticker(targetToken, sticker);
        return;
    }

    // Send the SERVER'S OWN MARKUP, not the rendered body. plainBodyText()
    // flattens html for the clipboard and for quote previews; using it here
    // sent a copy that had been through markup -> html -> plain text, which
    // ate every marker AND collapsed the blank lines between paragraphs.
    const int fwdId = msg.value("messageId").toInt();
    QString body = m_messages->forwardBodyFor(fwdId);
    if (body.isEmpty()) {
        // Not forwardable as markup: an optimistic send with no server copy
        // yet, or a rich object that is not prose. The flattened text beats
        // sending nothing, but say so -- a silent downgrade is how this went
        // unnoticed the first time.
        qWarning() << "forward: no raw markup for message" << fwdId
                   << "- falling back to flattened text";
        body = plainBodyText(msg);
    }
    if (!body.isEmpty())
        m_messages->sendMessageToToken(targetToken, body);
}

void MainWindow::addTranscriptLanguageActions(QMenu *menu, const QString &token, int messageId,
                                              int fileId, bool again)
{
    if (!menu || !m_chatPainter) return;
    VoiceTranscriptService *service = m_chatPainter->transcripts();
    // A pick applies to this one message: a conversation can be in several languages.
    // Names come from the server: a "&" would be taken for a shortcut marker.
    const auto add = [&](const QString &name, const QString &value) {
        QAction *a = menu->addAction(QString(name).replace(QLatin1Char('&'), QStringLiteral("&&")));
        connect(a, &QAction::triggered, service, [service, token, messageId, fileId, again, value]() {
            service->rememberLanguage(value);
            service->start(token, messageId, fileId, again, value);
        });
    };
    add(tr("Automatic"), QString());
    for (const QString &value : service->recentLanguages())
        add(service->languageName(value), value);
    menu->addSeparator();
    menu->addAction(tr("Other languages\u2026"), this, [this, token, messageId, fileId, again]() {
        pickTranscriptLanguage(token, messageId, fileId, again);
    });
}

// Every language the server's speech-to-text offers, searchable by name or code.
void MainWindow::pickTranscriptLanguage(const QString &token, int messageId, int fileId, bool again)
{
    if (!m_chatPainter) return;
    VoiceTranscriptService *service = m_chatPainter->transcripts();
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Transcription language"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *search = new QLineEdit(&dialog);
    search->setPlaceholderText(tr("Search languages"));
    search->setClearButtonEnabled(true);
    layout->addWidget(search);
    auto *list = new QListWidget(&dialog);
    for (const auto &language : service->availableLanguages()) {
        auto *item = new QListWidgetItem(language.name == language.value
            ? language.name : QStringLiteral("%1 (%2)").arg(language.name, language.value), list);
        item->setData(Qt::UserRole, language.value);
    }
    // The search field has the focus, so Enter there presses OK: a visible item
    // must always be current, or OK would close the dialog with nothing picked.
    if (!list->currentItem() && list->count() > 0)
        list->setCurrentRow(0);
    layout->addWidget(list);
    connect(search, &QLineEdit::textChanged, list, [list](const QString &query) {
        for (int i = 0; i < list->count(); ++i)
            list->item(i)->setHidden(!list->item(i)->text().contains(query.trimmed(), Qt::CaseInsensitive));
        if (!list->currentItem() || list->currentItem()->isHidden()) {
            for (int i = 0; i < list->count(); ++i) {
                if (!list->item(i)->isHidden()) {
                    list->setCurrentRow(i);
                    break;
                }
            }
        }
    });
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(list, &QListWidget::itemActivated, &dialog, &QDialog::accept);
    search->setFocus();
    if (dialog.exec() != QDialog::Accepted) return;
    const QListWidgetItem *picked = list->currentItem();
    if (!picked || picked->isHidden()) return;
    const QString value = picked->data(Qt::UserRole).toString();
    service->rememberLanguage(value);
    service->start(token, messageId, fileId, again, value);
}

// Put `messageId` on screen, fetching the history around it first when it is
// outside the loaded window. The ONE implementation.
//
// It has to be one, and not one per caller: the model tracks a single
// m_historyUntilTargetId, so a second chase armed while the first is in flight
// overwrites that target and strands the earlier watcher forever -- it would go
// on filtering for an id the model will never settle again. Owning the
// disconnect-then-arm sequence in a single place is what makes that
// unrepresentable. (setConversationToken's room-change cleanup does not help:
// it is never called for a same-room jump.)
void MainWindow::jumpToMessage(int messageId)
{
    if (messageId <= 0 || !m_messages) return;
    // A jump names the place to look at: the room must not move to a topic after it (#182).
    m_topicPullToken.clear();

    // Harmless when the target is not laid out yet -- scrollToMessage simply
    // finds nothing and returns.
    m_chatPainter->scrollToMessage(messageId);

    for (int i = 0; i < m_messages->rowCount(); ++i) {
        if (m_messages->data(m_messages->index(i), MessageListModel::IdRole).toInt() == messageId)
            return;   // already loaded; the scroll above did the work
    }

    QObject::disconnect(m_jumpConn);
    m_jumpConn = connect(m_messages, &MessageListModel::historyUntilSettled, this,
        [this, messageId](int settledId, bool ok) {
            if (settledId != messageId) return;
            QObject::disconnect(m_jumpConn);
            // ok == false means the message is gone (deleted, or expired out of
            // retention). Nothing to scroll to, and nothing worth interrupting
            // the user over -- the quote stays on screen either way.
            if (ok) m_chatPainter->scrollToMessage(messageId);
        });
    m_messages->loadHistoryUntil(messageId);
}

// Open the composer to edit `messageId`. The ONE implementation.
//
// Edit is reachable two ways -- the up-arrow shortcut and the right-click menu
// -- and both used to load the RENDERED text: one via plainBodyText(), one by
// inlining the same setHtml()/toPlainText() pair. Either way the markup was
// already gone, so saving an edit rewrote the message WITHOUT its formatting
// and destroyed the original in place. (That inlined copy is why grepping for
// plainBodyText did not turn up both sites. Both now go through
// talq::plainTextFromBodyHtml: grep for THAT.)
//
// `fallbackPlain` is used only when there is no server copy to read -- an
// optimistic send not yet acknowledged. Editing then flattens exactly as it
// used to, which is the old behaviour rather than a new failure.
void MainWindow::beginEditingMessage(int messageId, const QString &fallbackPlain)
{
    if (messageId <= 0 || !m_messages) return;

    QString source = m_messages->rawBodyFor(messageId);
    if (source.isEmpty()) {
        if (fallbackPlain.isEmpty()) return;
        qWarning() << "edit: no raw markup for message" << messageId
                   << "- editing the flattened text";
        source = fallbackPlain;
    }

    // Mentions arrive as @"id" -- exactly what the composer's own autocomplete
    // inserts (ComposerWidget.cpp:1180), so an edited mention round-trips
    // through the server unchanged. The composer refuses (and says why) while a
    // file is staged; the edit is armed only when it took it.
    if (m_composer->showEditingBar(source))
        m_editingMessageId = messageId;
}

MainWindow::~MainWindow()
{
    qInfo() << "[SHUTDOWN] ~MainWindow begin";   // 0.51.15 TEMP hang diag
#ifdef Q_OS_WIN
    WTSUnRegisterSessionNotification(reinterpret_cast<HWND>(winId()));
#endif
    // Folder sync: the destructor does not go through detachFolders(). Cut the
    // controller's signals to this window first (detach() emits stateChanged, and
    // nothing may run into a window being torn down), then detach it: no network
    // call (D18), the reply in flight dropped, every timer stopped.
    if (m_folderSync) {
        disconnect(m_folderSync, nullptr, this, nullptr);
        m_folderSync->detach();
    }
    // Settings sync: the same, as a quit (the sidecar is KEPT, so a change made in the last seconds
    // is found by the diff at the next start). The focus signal goes first: tearing the window down
    // changes the focused window, and nothing may run into a window being destroyed.
    disconnect(qApp, &QGuiApplication::focusWindowChanged, this, nullptr);
    if (m_settingsSync) {
        disconnect(m_settingsSync, nullptr, this, nullptr);
        m_settingsSync->detach(/*forgetSidecar*/ false);
    }
    if (m_noticeTimer)
        m_noticeTimer->stop();
    // m_callWindow is a parentless top-level (so it gets its own Windows
    // taskbar button); it has no QObject parent to auto-delete it.
    delete m_callWindow;
    m_callWindow = nullptr;
    delete m_ringCard;   // parentless too
    m_ringCard = nullptr;
    // m_imageViewer is likewise constructed with a null parent (own top-level
    // window) — same reasoning, same fix.
    delete m_imageViewer;
    delete m_videoWindow;        // shows m_video, which goes with the rest
    m_imageViewer = nullptr;
}

MainWindow::MainWindow(
    ApiClient *api,
    AuthManager *auth,
    ConversationListModel *conversations,
    MessageListModel *messages,
    ThreadListModel *threads,
    NotificationManager *notifications,
    PushClient *push,
    SignalingClient *signaling,
    MediaDeviceManager *deviceManager,
    CallManager *callManager,
    UserStatusManager *userStatus,
    DebugMonitor *debug,
    AppSettings *appSettings,
    QWidget *parent)
    : QMainWindow(parent)
    , m_api(api)
    , m_auth(auth)
    , m_conversations(conversations)
    , m_messages(messages)
    , m_threads(threads)
    , m_notifications(notifications)
    , m_push(push)
    , m_signaling(signaling)
    , m_deviceManager(deviceManager)
    , m_callManager(callManager)
    , m_userStatus(userStatus)
    , m_debug(debug)
    , m_appSettings(appSettings)
    , m_settings("TalQ", "TalQ")
{
    m_conversations->setThreadListModel(m_threads);
    // Window setup. Pre-release builds get a visible " — PRE-RELEASE"
    // suffix in the title bar so beta testers always know which channel
    // they're on (gated by the TALQ_PRERELEASE compile define that
    // build-release.sh --beta sets).
    updateWindowTitle();
    if (Organisation *org = Organisation::instance())
        connect(org, &Organisation::changed, this, &MainWindow::applyOrgLook);
    setWindowIcon(QIcon(":/logo.png"));
    setMinimumSize(380, 400);
    resize(380, 420);

    // Read settings
    m_settings.beginGroup("Theme");
    m_darkMode = m_settings.value("darkMode", true).toBool();
    m_themeId = PainterTheme::themeFromId(
        m_settings.value("theme", PainterTheme::themeId(PainterTheme::Theme::Vivid)).toString(),
        PainterTheme::Theme::Vivid);
    m_fontScale = m_settings.value("fontScale", 1.0).toReal();
    m_settings.endGroup();

    m_settings.beginGroup("General");
    m_closeBehavior = CloseBehavior::fromStored(m_settings.value(CloseBehavior::settingsKey()));
    m_linkPreviews = m_settings.value("linkPreviews", true).toBool();
    m_settings.endGroup();

    applyDarkPalette();

    // Stack for login/chat
    m_stack = new QStackedWidget(this);
    setCentralWidget(m_stack);

    // Sidebar folders. Created BEFORE buildChatPage(): that function wires the
    // sidebar's folder signals to this store, and a connect() to a null store
    // fails silently.
    m_folders = new FolderStore(this);

    // Folder sync (spec 2026-11-03-folder-sync-design.md). Created right after the
    // store it syncs, so Qt destroys it after the store (it checks for that, and
    // ~MainWindow detaches it first). A remote change is held while a sidebar drag
    // or a folder dialog is open (D22); the controller asks the gate itself.
    m_folderSync = new FolderSyncController(m_folders, m_api, this);
    m_folderSync->setApplyGate([this] { return folderApplyAllowed(); });
    m_noticeClock.start();   // monotonic (D34): the notice gate's only clock
    m_noticeTimer = new QTimer(this);
    m_noticeTimer->setSingleShot(true);
    connect(m_noticeTimer, &QTimer::timeout, this, &MainWindow::pumpNotices);
    // The controller's facts. Connected HERE, once, not with the Settings dialog:
    // notices must work when Settings was never opened. These slots only write the
    // switch key (enableFinished), push the Settings row, and offer notices. They
    // NEVER call syncNow(), enable() or disable(): those belong to the user's
    // button and switch.
    connect(m_folderSync, &FolderSyncController::stateChanged, this, &MainWindow::pushFolderSyncUi);
    // DIRECT on purpose: enableFinished(true) comes from inside enable()'s own
    // chain, before the first cycle starts. Queued, a `true` could land after the
    // user turned the switch off again and write enabled=true over their `false`.
    connect(m_folderSync, &FolderSyncController::enableFinished, this,
            [this](bool ok, const QString &reasonText) {
        onFolderSyncSwitchEvent(ok ? talq::FolderSyncSwitchEvent::EnableSucceeded
                                   : talq::FolderSyncSwitchEvent::EnableRefused,
                                reasonText);
        // On a refusal the controller has already turned itself off: no disable()
        // (D35); the push puts the switch back under a QSignalBlocker.
        pushFolderSyncUi();
    }, Qt::DirectConnection);
    connect(m_folderSync, &FolderSyncController::cycleFinished, this,
            [this](const talq::StateDiff &diff, bool firstAfterEnable, bool uploaded) {
        m_notices.episodeEnded();   // a success ends a problem episode; a pending (c) goes
        const bool foldersExist = m_folders && !m_folders->state().folders.isEmpty();
        const bool groupedByFolders = m_sidebar && m_sidebar->groupMode() == SidebarPainter::GroupFolders;
        if (const std::optional<talq::NoticeId> id =
                talq::noticeForCycle(diff, firstAfterEnable, uploaded, foldersExist, groupedByFolders))
            raiseFolderNotice(*id);
        m_notices.kick();
        pumpNotices();
        pushFolderSyncUi();
    });
    connect(m_folderSync, &FolderSyncController::problemRaised, this,
            [this](talq::FolderSyncPause reason) {
        if (const std::optional<talq::NoticeId> id = talq::noticeForPause(reason))
            raiseFolderNotice(*id);
        m_notices.kick();
        pumpNotices();
        pushFolderSyncUi();
    });
    connect(m_folderSync, &FolderSyncController::attemptFailed, this, [this]() {
        if (const std::optional<talq::NoticeId> id = talq::noticeForFailedAttempt(
                m_folderSync->consecutiveFailures(), m_folderSync->failureSpanMs(),
                m_api && m_api->isServerReachable()))
            raiseFolderNotice(*id);
        m_notices.kick();
        pumpNotices();
        pushFolderSyncUi();
    });
    // A notice that notifySilently refused (notifications off, Do Not Disturb) is
    // HELD until the next kick(). The controller's facts kick it, but a terminal
    // pause produces none (its poll is refused), so it is also asked again
    // whenever one of the two reasons may have gone: the notifications switch
    // changed, or the user's status changed. Silent path only, and no loop: a
    // notice refused again is held again, with no timer, until the next signal.
    if (m_notifications) {
        connect(m_notifications, &NotificationManager::notificationsEnabledChanged, this, [this]() {
            m_notices.kick();
            pumpNotices();
        });
    }
    if (m_userStatus) {
        connect(m_userStatus, &UserStatusManager::statusChanged, this, [this]() {
            // One event-loop turn later: main.cpp's applyDnd sets the Do Not
            // Disturb flag from this SAME signal and is connected after this
            // window is built, so it runs after this slot.
            QTimer::singleShot(0, this, [this]() {
                m_notices.kick();
                pumpNotices();
            });
        });
    }
    // Quit paths this window cannot see through its own events (D18). Windows
    // session end asks for commitData first: only the flag, because the shutdown
    // can still be cancelled (and if it is not, aboutToQuit follows). aboutToQuit
    // is certain: stop sync for good. Connected before buildChatPage()'s own
    // aboutToQuit flush, so the store is flushed here while the controller still
    // listens to it (that later flush is then a no-op).
    connect(qApp, &QGuiApplication::commitDataRequest, this, [this]() { m_folderSyncQuitting = true; });
    connect(qApp, &QCoreApplication::aboutToQuit, this, &MainWindow::stopFolderSyncForQuit);

    // Settings sync (#67, spec 2026-12-07-settings-sync-design.md). Its own controller, switch and
    // file, independent of folder sync. It applies what another device chose through the applier
    // below (the same setters a pick uses), and every local writer of the eight settings nudges it
    // (noteSettingsChange); it judges everything else. Its slots here only push the Settings row and
    // write the switch key back to off after a refused first cycle.
    m_settingsSync = new SettingsSyncController(m_api, this);
    m_settingsSync->setApplier([this](const talq::settingssync::LocalMap &values) { applySyncedSettings(values); });
    connect(m_settingsSync, &SettingsSyncController::stateChanged, this, &MainWindow::pushSettingsSyncUi);
    connect(&talq::stickers::Store::instance(), &talq::stickers::Store::addedChanged, this,
            [this](const QString &id) { noteSettingsChange(talq::settingssync::stickerKey(id).toLatin1().constData()); });
    connect(m_settingsSync, &SettingsSyncController::enableFinished, this,
            [this](bool ok, const QString &reasonText) {
        if (!ok && !m_folderSyncStopped) {
            const QString key = talq::settingssync::enabledKey(m_settingsSyncScope);
            if (!key.isEmpty())
                m_settings.setValue(key, false);   // the controller has already turned itself off
        }
        m_settingsSyncRefusal = ok ? QString() : reasonText;
        pushSettingsSyncUi();
    });
    // "Send debug log" (#193). Created here, not with the Settings dialog: it also keeps the
    // user's own debug-log room out of the conversation list, from the first list on.
    m_debugLog = new DebugLogSender(m_api, m_auth, m_conversations, m_messages, this);
    connect(m_debugLog, &DebugLogSender::changed, this, &MainWindow::pushDebugLogUi);
    // Settings sync's "in front" (S15) is the APPLICATION's: some TalQ window is active. Judged on
    // every change of the focused window, not on this window's own activation, so leaving TalQ from
    // Settings or the call window stops the poll too (checkSettingsSyncFront). Cut in ~MainWindow.
    connect(qApp, &QGuiApplication::focusWindowChanged, this, [this]() { checkSettingsSyncFront(); });
    connect(qApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState) { updateWatchedRoom(); });
    m_watchTick.setInterval(5000);
    connect(&m_watchTick, &QTimer::timeout, this, &MainWindow::updateWatchedRoom);
    m_watchTick.start();
    // The message sound's writers (Settings and the tray's Sound submenu) and "Count muted chats"
    // all end in NotificationManager's setters.
    if (m_notifications) {
        connect(m_notifications, &NotificationManager::soundIdChanged, this,
                [this]() { noteSettingsChange("message_sound"); });
        connect(m_notifications, &NotificationManager::countMutedChatsChanged, this,
                [this]() { noteSettingsChange("count_muted"); });
    }

    buildLoginPage();
    buildChatPage();

    m_stack->setCurrentWidget(m_loginWidget);

    // Geometry save timer (debounced)
    m_saveGeometryTimer.setSingleShot(true);
    m_saveGeometryTimer.setInterval(300);
    connect(&m_saveGeometryTimer, &QTimer::timeout, this, &MainWindow::saveWindowState);

    // 0.40.2 —auto-install-on-idle tick. The timer is armed only while
    // an update is downloaded and the user hasn't opted out; the slot
    // handles its own stop condition.
    connect(&m_autoInstallTick, &QTimer::timeout,
            this, &MainWindow::onUpdateAutoInstallTick);
    // Post-call grace for an install the user accepted. A member rather than a
    // QTimer::singleShot so that Cancel auto-install, the countdown taking the
    // install back, and the launch itself can all stop it.
    m_postCallGraceTimer.setSingleShot(true);
    connect(&m_postCallGraceTimer, &QTimer::timeout,
            this, &MainWindow::maybeLaunchPendingInstaller);

    // 0.40.16 — TalQ-input idle metric. Global event filter on qApp so
    // every mouse/key/wheel event that flows through OUR app event loop
    // timestamps m_lastTalqInputMs. Events targeted at other processes
    // never reach this filter — so background activity in a browser /
    // IDE / etc. no longer resets the auto-install countdown. Seed to
    // "now" so a freshly-launched TalQ doesn't read as idle-since-epoch.
    m_lastTalqInputMs = QDateTime::currentMSecsSinceEpoch();
    qApp->installEventFilter(this);

    // Dark title bar on Windows
#ifdef Q_OS_WIN
    HWND hwnd = reinterpret_cast<HWND>(winId());
    if (!WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION))
        qWarning() << "[STATUS] Windows session notifications unavailable";
    BOOL darkMode = TRUE;
    DwmSetWindowAttribute(hwnd, 20, &darkMode, sizeof(darkMode));
    // Register for the taskbar-button-created broadcast so nativeEvent() can
    // re-apply the unread overlay badge whenever Windows (re)creates our
    // taskbar button. Without this, a badge set while we were hidden in the
    // tray is dropped and never reappears on restore — which is why the badge
    // never showed on the taskbar button despite the tray badge working.
    m_taskbarButtonCreatedMsg = RegisterWindowMessageW(L"TaskbarButtonCreated");
#endif

    // ── Keyboard shortcuts ──
    // Zoom: the whole interface, live (talq::zoom), through the same steps as
    // Settings > Appearance > Interface size. Ctrl+0 also puts back a chat text
    // size left from the old text-only zoom.
    const auto setZoom = [this](double z) {
        talq::zoom::apply(z);
        talq::zoom::store(z);
        if (m_settingsDialog)
            m_settingsDialog->showInterfaceScale(z);
    };
    for (const char *keys : {"Ctrl+=", "Ctrl++"}) {
        auto *zoomIn = new QShortcut(QKeySequence(keys), this);
        connect(zoomIn, &QShortcut::activated, this, [setZoom]() {
            setZoom(talq::zoom::step(talq::zoom::stored(), +1));
        });
    }

    auto *zoomOut = new QShortcut(QKeySequence("Ctrl+-"), this);
    connect(zoomOut, &QShortcut::activated, this, [setZoom]() {
        setZoom(talq::zoom::step(talq::zoom::stored(), -1));
    });

    auto *zoomReset = new QShortcut(QKeySequence("Ctrl+0"), this);
    connect(zoomReset, &QShortcut::activated, this, [this, setZoom]() {
        setZoom(1.0);
        if (!qFuzzyCompare(m_fontScale, 1.0))
            applyFontScale(1.0);
    });

    auto *toggleDark = new QShortcut(QKeySequence("Ctrl+D"), this);
    connect(toggleDark, &QShortcut::activated, this, [this]() {
        applyThemeId(PainterTheme::cycle(m_themeId));
    });

    // Unread view on / back, the same as a tap of the search row's Unread button. Only while the
    // chat list is on screen: on the login page there is no list to change.
    auto *unreadView = new QShortcut(QKeySequence(QString::fromLatin1(kUnreadViewKeys)), this);
    unreadView->setAutoRepeat(false);   // a held chord must not flip on and straight back off
    connect(unreadView, &QShortcut::activated, this, [this]() {
        if (m_stack && m_chatPage && m_stack->currentWidget() == m_chatPage)
            toggleUnreadView();
    });

    // The chat list narrow or whole; the topic list; the next topic with something new.
    const auto onChatPage = [this]() { return m_stack && m_chatPage && m_stack->currentWidget() == m_chatPage; };
    auto *rail = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+L")), this);
    rail->setAutoRepeat(false);
    connect(rail, &QShortcut::activated, this, [this, onChatPage]() {
        if (onChatPage()) setSidebarSqueezed(!m_sidebarSqueezed);
    });
    auto *topics = new QShortcut(QKeySequence(QStringLiteral("Ctrl+T")), this);
    topics->setAutoRepeat(false);
    connect(topics, &QShortcut::activated, this, [this, onChatPage]() { if (onChatPage()) openTopicList(); });
    for (const int dir : {1, -1}) {
        auto *next = new QShortcut(QKeySequence(dir > 0 ? QStringLiteral("Alt+Shift+Down")
                                                        : QStringLiteral("Alt+Shift+Up")), this);
        connect(next, &QShortcut::activated, this, [this, onChatPage, dir]() { if (onChatPage()) goToUnreadTopic(dir); });
    }

    // Start minimized: the user's setting, or a relaunch by the auto-updater
    // of a TalQ that was minimized or in the tray when it installed (written
    // by maybeLaunchPendingInstaller). The relaunch flag is one-shot.
    m_startMinimizedPending = m_settings.value(QStringLiteral("startMinimized"), false).toBool()
        || m_settings.value(QStringLiteral("updates/relaunchMinimized"), false).toBool();
    m_settings.remove(QStringLiteral("updates/relaunchMinimized"));

    // ── Auth signals ──
    connect(m_auth, &AuthManager::restoringChanged, this, [this]() {
        if (!m_auth->isRestoringSession() && !m_auth->isChangingAccount()) {
            if (m_auth->isLoggedIn()) {
                switchToChat();
            } else {
                switchToLogin();
            }
        }
    });

    connect(m_auth, &AuthManager::loggedInChanged, this, [this]() {
        if (m_auth->isRestoringSession()) return;
        if (m_auth->isLoggedIn()) {
            m_composerDrafts = m_parkedDrafts.take(m_auth->slot());   // empty but after a change of account
            switchToChat();
        } else if (m_auth->isChangingAccount()) {
            saveWindowState();   // the next account comes into this window
            closeOpenChat();
        } else {
            saveWindowState();
            switchToLogin();
        }
    });

    connect(m_auth, &AuthManager::accountChanged, this, [this]() {
        // Drafts of an account that was signed out go with it.
        QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
        for (const QString &slot : m_parkedDrafts.keys()) {
            if (!talq::accounts::isSignedIn(accounts, slot)) m_parkedDrafts.remove(slot);
        }
        for (const QString &slot : m_ownPictures.keys()) {
            if (!talq::accounts::isSignedIn(accounts, slot)) m_ownPictures.remove(slot);
        }
        // User names, file and message numbers belong to one server: the next one has others by the same.
        m_sidebar->setOwnSlot(m_auth->slot());
        // The people a search found are of the account before; the same name here can be somebody else.
        m_peopleTimer.stop();
        ++m_peopleGen;
        m_sidebar->setPeople({});
        m_searchField->clear();
        m_header->forgetAvatars();
        m_chatPainter->forgetAccount();
        if (m_home) m_home->forgetPictures();
        if (m_audio) m_audio->stop();
        m_audioCache.clear();
        m_audioFetching.clear();
        m_audioQuietFetching.clear();
        m_audioWaiters.clear();
        m_composer->forgetAccount();
        closeAccountDialogs();
        showAccountIdentity();
        refreshAccounts();
    });
    connect(m_auth, &AuthManager::accountRemoved, this, [this](const QString &slot) { m_sidebar->forgetAccount(slot); });
    connect(m_auth, &AuthManager::accountRefused, this, [this](const QString &slot) { m_sidebar->forgetAccount(slot); });
    // Its access was ended while it is on screen. Not in a call: the next look at the list asks again.
    connect(m_conversations, &ConversationListModel::unauthorized, this, [this]() {
        if (m_callManager->state() == CallManager::Idle) m_auth->confirmSignIn();
    });
    connect(m_auth, &AuthManager::signInRefused, this, [this]() {
        if (m_callManager->state() != CallManager::Idle) return;
        closeOpenChat();             // what is in the composer becomes the chat's draft
        m_messages->parkOutbox();
        if (!m_composerDrafts.isEmpty()) m_parkedDrafts.insert(m_auth->slot(), m_composerDrafts);
        m_auth->leaveRefused();
    });
    connect(m_auth, &AuthManager::userInfoChanged, this, &MainWindow::refreshAccounts);
    connect(m_auth, &AuthManager::serverInfoChanged, this, &MainWindow::refreshAccounts);
    connect(m_auth, &AuthManager::accountChangeFailed, this, [this](const QString &name, bool refused) {
        m_openAfterChange.clear();
        m_answerAfterChange.reset();
        showToastFor(refused ? tr("%1 has to sign in again.").arg(name)
                             : tr("%1 cannot be reached now.").arg(name), 5000);
    });

    // Notify manager
    m_notifications->setWindow(this);
    connect(m_notifications, &NotificationManager::showRequested, this, &MainWindow::restoreFromTray);

    // Center on screen
    if (auto *screen = QApplication::primaryScreen()) {
        QRect geo = screen->availableGeometry();
        move(geo.center() - QPoint(width()/2, height()/2));
    }
}

void MainWindow::buildLoginPage()
{
    m_loginWidget = new LoginWidget(m_auth, m_stack);
    connect(m_loginWidget, &LoginWidget::otherAccountsWanted, this, &MainWindow::showAccountsMenu);
    m_stack->addWidget(m_loginWidget);
}

void MainWindow::observeShiftUsers()
{
    if (!m_shiftStatus || !m_conversations || !m_auth->slot().isEmpty())
        return;

    QStringList uids;
    const int n = m_conversations->rowCount();
    uids.reserve(n);
    for (int i = 0; i < n; ++i) {
        const QModelIndex idx = m_conversations->index(i);
        // 1:1 only -- exactly like every other per-person indicator in the
        // app. A group room has no single "the other person" to report on.
        if (idx.data(ConversationListModel::TypeRole).toInt() != 1)
            continue;
        const QString uid = idx.data(ConversationListModel::ActorIdRole).toString();
        if (!uid.isEmpty())
            uids << uid;
    }
    m_shiftStatus->observe(uids);
}

void MainWindow::buildChatPage()
{
    m_chatPage = new QWidget(m_stack);
    auto *mainLayout = new QHBoxLayout(m_chatPage);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // ── Sidebar column ──
    m_sidebarHost = new QWidget(m_chatPage);
    m_sidebarHost->installEventFilter(this);   // placeSidebar()
    m_sidebarCol = new QWidget(m_chatPage);
    m_sidebarCol->setAutoFillBackground(true); // it lies over others while it is open
    m_sidebarCol->installEventFilter(this);    // the mouse comes to it: checkListPeek()
    m_openShadow = new talq::EdgeShadow(m_chatPage);
    m_folderStrip = new FolderStrip(m_chatPage);
    m_folderStrip->setTheme(m_themeId);
    m_folderStrip->hide();
    m_accountStrip = new AccountStrip(m_chatPage);
    m_accountStrip->setTheme(m_themeId);
    m_accountStrip->hide();
    mainLayout->addWidget(m_accountStrip);
    connect(m_accountStrip, &AccountStrip::picked, this, &MainWindow::pickAccount);
    connect(m_accountStrip, &AccountStrip::addWanted, this, &MainWindow::addAccount, Qt::QueuedConnection);
    connect(m_accountStrip, &AccountStrip::menuWanted, this, &MainWindow::showAccountsMenu, Qt::QueuedConnection);
    m_peekTimer.setInterval(80);
    connect(&m_peekTimer, &QTimer::timeout, this, &MainWindow::checkListPeek);
    auto *sidebarCol = m_sidebarCol;
    auto *sidebarLayout = new QVBoxLayout(sidebarCol);
    sidebarLayout->setContentsMargins(0, 0, 0, 0);
    sidebarLayout->setSpacing(0);

    // Warm-dispatch search field — pill-shaped, low-contrast until focused.
    m_searchField = new QLineEdit(sidebarCol);
    m_searchField->setObjectName("sbSearch");
    m_searchField->setPlaceholderText(tr("Search chats"));
    m_searchField->setMinimumHeight(32);
    // An "x" at the right end while there is text, and Esc clearing it. Both empty the field
    // through its textChanged, the one path into SidebarPainter::setFilterText (below).
    talq::searchclear::attach(m_searchField, PainterTheme(m_themeId));

    m_filterBtn = new QPushButton(QStringLiteral(""), sidebarCol);  // Filter (funnel)
    m_filterBtn->setObjectName("sbIcon");
    m_filterBtn->setFixedSize(30, 30);
    m_filterBtn->setFocusPolicy(Qt::NoFocus);
    m_filterBtn->setCursor(Qt::PointingHandCursor);
    m_filterBtn->setToolTip(tr("Sort and filter conversations"));

    m_filterMenu = new QMenu(m_filterBtn);
    auto *sortGroup = m_sortGroup = new QActionGroup(m_filterMenu);
    sortGroup->setExclusive(true);
    m_filterMenu->addSection(tr("Sort by"));
    struct ModeDef { const char *label; int mode; };
    const ModeDef sortDefs[] = {
        { QT_TR_NOOP("Recent activity"), SidebarPainter::SortRecent },
        { QT_TR_NOOP("Unread first"),    SidebarPainter::SortUnread },
        { QT_TR_NOOP("Name (A–Z)"), SidebarPainter::SortName },
    };
    for (const auto &d : sortDefs) {
        QAction *a = m_filterMenu->addAction(tr(d.label));
        a->setCheckable(true);
        a->setData(d.mode);
        sortGroup->addAction(a);
    }
    auto *filterGroup = m_filterGroup = new QActionGroup(m_filterMenu);
    filterGroup->setExclusive(true);
    m_filterMenu->addSection(tr("Show"));
    const ModeDef filterDefs[] = {
        { QT_TR_NOOP("All conversations"), SidebarPainter::FilterAll },
        { QT_TR_NOOP("Unread"),            SidebarPainter::FilterUnread },
        { QT_TR_NOOP("Favorites"),         SidebarPainter::FilterFavorites },
        { QT_TR_NOOP("Direct messages"),   SidebarPainter::FilterDirect },
        { QT_TR_NOOP("Groups"),            SidebarPainter::FilterGroups },
        { QT_TR_NOOP("Archived"),          SidebarPainter::FilterArchived },
    };
    for (const auto &d : filterDefs) {
        QAction *a = m_filterMenu->addAction(tr(d.label));
        a->setCheckable(true);
        a->setData(d.mode);
        filterGroup->addAction(a);
    }

    // Group by: None / Tags / Folders. One choice instead of the old "Group by
    // tag" checkbox, because two grouping systems must not both own the header
    // rows. Built HERE, not in rebuildTagFilterMenu(): that function returns
    // early on an empty tag list and deletes its actions on every tag refresh,
    // so an entry placed there would not exist on a server without tags, and
    // folders are local. Everything the tag refresh appends lands AFTER this.
    m_filterMenu->addSeparator();
    m_railAct = m_filterMenu->addAction(tr("Icons and counters only\tCtrl+Shift+L"));
    connect(m_railAct, &QAction::triggered, this, [this]() { setSidebarSqueezed(true); });
    m_groupMenu = m_filterMenu->addMenu(tr("Group by"));
    m_groupModeGroup = new QActionGroup(m_groupMenu);
    m_groupModeGroup->setExclusive(true);
    const ModeDef groupDefs[] = {
        { QT_TR_NOOP("None"),    talq::kSidebarGroupNone },
        { QT_TR_NOOP("Tags"),    talq::kSidebarGroupTags },
        { QT_TR_NOOP("Folders"), talq::kSidebarGroupFolders },
    };
    for (const auto &d : groupDefs) {
        QAction *a = m_groupMenu->addAction(tr(d.label));
        a->setCheckable(true);
        a->setData(d.mode);
        m_groupModeGroup->addAction(a);
    }
    m_groupMenu->addSeparator();
    m_groupNewFolderAct = m_groupMenu->addAction(tr("New folder…"));
    // The passive folders notice: hidden until syncGroupByMenu() has something
    // to say. Disabled, so it reads as information and cannot be clicked.
    m_groupNoticeSep = m_groupMenu->addSeparator();
    m_groupNoticeAct = m_groupMenu->addAction(QString());
    m_groupNoticeAct->setEnabled(false);
    m_groupNoticeSep->setVisible(false);
    m_groupNoticeAct->setVisible(false);

    connect(m_filterBtn, &QPushButton::clicked, this, [this]() {
        m_filterMenu->popup(m_filterBtn->mapToGlobal(
            QPoint(0, m_filterBtn->height() + 2)));
    });

    // One-tap "Unread" (#190): a shortcut to the menu's Unread view, not a filter of its own
    // (core/UnreadToggleLogic.h). Checkable so a screen reader announces its state; the checked
    // state, look and tooltip are set from the CURRENT view in restyleChrome(), so the menu,
    // the shortcut and a synced value move it too. Mail glyph (Segoe MDL2/Fluent U+E715).
    m_unreadBtn = new QPushButton(QStringLiteral("\uE715"), sidebarCol);
    m_unreadBtn->setObjectName("sbIcon");
    m_unreadBtn->setFixedSize(30, 30);
    m_unreadBtn->setFocusPolicy(Qt::NoFocus);
    m_unreadBtn->setCursor(Qt::PointingHandCursor);
    m_unreadBtn->setCheckable(true);
    m_unreadBtn->setAccessibleName(tr("Unread only"));
    connect(m_unreadBtn, &QPushButton::clicked, this, &MainWindow::toggleUnreadView);
    if (m_conversations) {
        connect(m_conversations, &ConversationListModel::totalUnreadChanged, this, &MainWindow::styleUnreadButton);
        connect(m_conversations, &ConversationListModel::totalUnreadChanged, this, &MainWindow::refreshAccounts);   // the tabs
    }

    m_railBtn = new QPushButton(sidebarCol);   // minify, or the pin (showListLooks)
    m_railBtn->setObjectName("sbIcon");
    m_railBtn->setFixedSize(30, 30);
    m_railBtn->setFocusPolicy(Qt::NoFocus);
    m_railBtn->setCursor(Qt::PointingHandCursor);
    connect(m_railBtn, &QPushButton::clicked, this, [this]() { setSidebarSqueezed(!m_sidebarSqueezed); });

    // As icons there is no room for the field: its magnifier alone, at the same place. The list opens
    // under the mouse on the way to it, and then the field is what gets the click.
    m_railSearchBtn = new QPushButton(QStringLiteral("\uE721"), sidebarCol);
    m_railSearchBtn->setFixedSize(32, 32);
    m_railSearchBtn->setFocusPolicy(Qt::NoFocus);
    m_railSearchBtn->setCursor(Qt::PointingHandCursor);
    m_railSearchBtn->setToolTip(tr("Search"));
    m_railSearchBtn->setAccessibleName(tr("Search"));
    m_railSearchBtn->hide();
    connect(m_railSearchBtn, &QPushButton::clicked, this, [this]() {
        showCalls(false);
        openList(true);
        m_listSearch = true;
        m_searchField->setFocus();
        m_peekTimer.start();
    });
    talq::searchclear::attachMagnifier(m_searchField);

    m_searchRow = new QWidget(sidebarCol);
    auto *searchRowLayout = new QHBoxLayout(m_searchRow);
    searchRowLayout->setContentsMargins(22, 6, 10, 6);   // the magnifier above the middle of the pictures
    searchRowLayout->setSpacing(4);   // the buttons stand under those of the bar above
    searchRowLayout->addWidget(m_railSearchBtn, 0, Qt::AlignLeft);
    searchRowLayout->addWidget(m_searchField, 1);
    searchRowLayout->addWidget(m_unreadBtn);
    searchRowLayout->addWidget(m_filterBtn);
    m_callsBack = new QPushButton(QStringLiteral("\u2190  ") + tr("Back to chats"), sidebarCol);
    m_callsBack->setAccessibleName(tr("Back to chats"));
    m_callsBack->setFixedHeight(32);
    m_callsBack->setFocusPolicy(Qt::NoFocus);
    m_callsBack->setCursor(Qt::PointingHandCursor);
    m_callsBack->hide();
    connect(m_callsBack, &QPushButton::clicked, this, [this]() { showCalls(false); });
    searchRowLayout->insertWidget(0, m_callsBack, 1);
    auto *searchRow = m_searchRow;

    // ── User profile header ──
    m_profileBar = new QWidget(sidebarCol);
    auto *profileBar = m_profileBar;
    profileBar->setFixedHeight(54);   // as the topics' and the chat's header beside it
    profileBar->installEventFilter(this);

    auto *profileLayout = new QHBoxLayout(profileBar);
    // The own picture stands above the middle of the chats' pictures, in the whole list and as icons.
    profileLayout->setContentsMargins(20, 9, 10, 9);
    profileLayout->setSpacing(4);

    auto *profileAvatar = new QLabel(profileBar);
    profileAvatar->setObjectName("sbAvatar");
    profileAvatar->setFixedSize(36, 36);
    profileLayout->addWidget(profileAvatar, 0, Qt::AlignLeft | Qt::AlignVCenter);

    m_profileNameLabel = new talq::ElidedLabel(profileBar);
    m_profileNameLabel->setObjectName("sbName");

    // Glanceable status readout under the name; click to open the picker.
    m_statusPill = new QPushButton(profileBar);
    m_statusPill->setObjectName("sbStatusPill");
    m_statusPill->setFlat(true);
    m_statusPill->setCursor(Qt::PointingHandCursor);
    m_statusPill->setFocusPolicy(Qt::NoFocus);
    m_statusPill->setMinimumWidth(1);   // its text gives way to the buttons beside it (refreshStatusIndicator)
    connect(m_statusPill, &QPushButton::clicked, this, &MainWindow::openStatusPopover);

    auto *idCol = m_identityCol = new QWidget(profileBar);
    idCol->installEventFilter(this);
    auto *idLay = new QVBoxLayout(idCol);
    idLay->setContentsMargins(0, 0, 0, 0);
    idLay->setSpacing(1);
    idLay->addWidget(m_profileNameLabel);
    idLay->addWidget(m_statusPill, 0, Qt::AlignLeft);
    profileLayout->addSpacing(4);
    profileLayout->addWidget(idCol, 1);

    // Own presence dot, overlaid on the avatar's bottom-right corner
    // (same vocabulary as the contacts' dots).
    m_statusDot = new StatusDot(profileAvatar);
    m_statusDot->move(profileAvatar->width() - m_statusDot->width(),
                      profileAvatar->height() - m_statusDot->height());
    m_statusDot->show();
    m_otherDot = new StatusDot(profileAvatar);
    m_otherDot->move(profileAvatar->width() - m_otherDot->width(), 0);
    m_otherDot->hide();

    // Home, New chat and Settings: one group, on screen in every form the list has (arrangeHeader).
    m_navBox = new QWidget(profileBar);
    auto *navLayout = new QBoxLayout(QBoxLayout::LeftToRight, m_navBox);
    navLayout->setContentsMargins(0, 0, 0, 0);
    navLayout->setSpacing(4);
    profileLayout->addWidget(m_navBox);

    m_callsBtn = new CallsButton(m_navBox);
    navLayout->addWidget(m_callsBtn);
    connect(m_callsBtn, &QPushButton::clicked, this, [this]() { showCalls(!callsShown()); });

    auto *homeBtn = new QPushButton(QStringLiteral("\uE80F"), m_navBox);
    homeBtn->setObjectName("sbIcon");
    homeBtn->setFixedSize(30, 30);
    homeBtn->setFocusPolicy(Qt::NoFocus);
    homeBtn->setToolTip(tr("Home"));
    homeBtn->setAccessibleName(tr("Home"));
    homeBtn->setCursor(Qt::PointingHandCursor);
    navLayout->addWidget(homeBtn);
    connect(homeBtn, &QPushButton::clicked, this, [this]() { emit m_sidebar->homeRequested(); });

    auto *newChatBtn = new QPushButton(QStringLiteral("\uE70F"), m_navBox);  // a pencil: the plus beside it is for topics
    newChatBtn->setObjectName("sbIcon");
    newChatBtn->setFixedSize(30, 30);
    newChatBtn->setFocusPolicy(Qt::NoFocus);
    newChatBtn->setToolTip(tr("New chat"));
    newChatBtn->setAccessibleName(tr("New chat"));
    newChatBtn->setCursor(Qt::PointingHandCursor);
    navLayout->addWidget(newChatBtn);
    // Left-click starts a new conversation; right-click offers Note to self.
    //
    // Note to self is a real Talk conversation (room type 6) that TalQ has
    // always been able to DISPLAY -- it paints the bookmark avatar for it and
    // excludes it from call buttons -- but could never create, because the
    // room is only brought into existence by asking the server for it. So a
    // user who lived in TalQ had no way to get one without opening the web UI.
    connect(newChatBtn, &QPushButton::clicked, this, &MainWindow::openNewChatDialog);
    newChatBtn->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(newChatBtn, &QPushButton::customContextMenuRequested, this,
            [this, newChatBtn](const QPoint &pos) {
        if (!m_auth || !m_auth->capabilities().supportsNoteToSelf()) return;
        QMenu menu(this);
        QAction *note = menu.addAction(tr("Note to self"));
        if (menu.exec(newChatBtn->mapToGlobal(pos)) != note) return;
        m_api->fetchNoteToSelf([this](bool ok, const QJsonObject &data, int) {
            if (!ok) {
                qWarning() << "note-to-self: server refused";
                return;
            }
            const QString token = data.value(QStringLiteral("token")).toString();
            if (token.isEmpty()) return;
            // The room may be brand new -- refresh so the sidebar knows about
            // it before we try to select it.
            m_conversations->refresh();
            QTimer::singleShot(400, this, [this, token]() { openConversation(token); });
        });
    });

    auto *settingsBtn = new QPushButton(QStringLiteral("\uE713"), m_navBox);     // Settings (gear)
    settingsBtn->setObjectName("sbIcon");
    settingsBtn->setFixedSize(30, 30);
    settingsBtn->setFocusPolicy(Qt::NoFocus);
    settingsBtn->setToolTip(tr("Settings"));
    settingsBtn->setAccessibleName(tr("Settings"));
    settingsBtn->setCursor(Qt::PointingHandCursor);
    navLayout->addWidget(settingsBtn);

    connect(settingsBtn, &QPushButton::clicked, this, [this]() {
        openSettings();
        m_settingsDialog->exec();
    });

    sidebarLayout->addWidget(profileBar);
    sidebarLayout->addWidget(searchRow);
    m_accountTabs = new AccountTabs(sidebarCol);
    m_accountTabs->setTheme(m_themeId);
    m_accountTabs->hide();
    sidebarLayout->addWidget(m_accountTabs);
    connect(m_accountTabs, &AccountTabs::allPicked, this, [this]() { showTogether(true); });
    connect(m_accountTabs, &AccountTabs::picked, this, [this](const QString &slot) {
        if (pickAccount(slot)) showTogether(false);
    });
    connect(m_accountTabs, &AccountTabs::menuWanted, this, &MainWindow::showAccountsMenu, Qt::QueuedConnection);

    // People from the server's directory who have no one-to-one chat yet: the
    // sidebar shows them as a "Start a new chat" section while a search is on.
    m_peopleTimer.setSingleShot(true);
    m_peopleTimer.setInterval(250);
    connect(&m_peopleTimer, &QTimer::timeout, this, &MainWindow::runPeopleSearch);
    connect(m_searchField, &QLineEdit::textChanged, this, [this]() {
        ++m_peopleGen;   // a reply still on its way answers an older query: drop it
        m_peopleTimer.start();
    });

    m_profileAvatarLabel = profileAvatar;
    m_profileAvatarLabel->setCursor(Qt::PointingHandCursor);
    // Make avatar clickable — open settings on click
    m_profileAvatarLabel->setAttribute(Qt::WA_TransparentForMouseEvents, false);
    m_profileAvatarLabel->installEventFilter(this);

    // Update profile when auth changes
    connect(m_auth, &AuthManager::loggedInChanged, this, [this]() {
        if (m_auth->isLoggedIn()) {
            m_profileNameLabel->setText(m_auth->displayName());
            loadProfileAvatar(m_profileAvatarLabel);
        }
    });

    // Also reload avatar/name once user info is fetched (userId may arrive late)
    connect(m_auth, &AuthManager::userInfoChanged, this, [this]() {
        if (m_auth->isLoggedIn()) {
            m_profileNameLabel->setText(m_auth->displayName());
            if (!m_auth->userId().isEmpty())
                loadProfileAvatar(m_profileAvatarLabel);
        }
    });

    // Also set immediately if already logged in
    if (m_auth->isLoggedIn()) {
        m_profileNameLabel->setText(m_auth->displayName());
        loadProfileAvatar(m_profileAvatarLabel);
    }

    connect(m_userStatus, &UserStatusManager::statusChanged,
            this, &MainWindow::refreshStatusIndicator);
    refreshStatusIndicator();

    // Shift status shares CtiService's ERP address and credential (both are
    // static accessors), so it has no ordering dependency on m_cti and can be
    // built here, before the painters that read it.
    m_shiftStatus = new ShiftStatusService(this);

    m_sidebar = new SidebarPainter(sidebarCol);
    m_sidebar->setModel(m_conversations);
    m_sidebar->setApi(m_api);
    m_sidebar->setSignaling(m_signaling);
    m_sidebar->setShiftStatus(m_auth->slot().isEmpty() ? m_shiftStatus : nullptr);
    connect(m_auth, &AuthManager::accountChanged, this, &MainWindow::applyShiftAccount);
    m_sidebar->setTheme(m_themeId);
    sidebarLayout->addWidget(m_sidebar, 1);
    m_callLog = new talq::CallLog(this);
    m_callHistory = new talq::CallHistory(m_api, m_conversations, m_callLog, this);
    m_callsList = new CallsList(m_callLog, m_conversations, m_sidebar, sidebarCol);
    m_callsList->setTheme(m_themeId);
    m_callsList->hide();
    sidebarLayout->addWidget(m_callsList, 1);
    connect(m_callsList, &CallsList::newMissedChanged, this, [this]() { m_callsBtn->setMissed(m_callsList->newMissed()); });
    connect(m_callsList, &CallsList::callRequested, this, &MainWindow::callFromList);
    connect(m_callsList, &CallsList::chatRequested, this, [this](const QString &token) {
        m_listSearch = false;
        openConversation(token);
    });
    connect(m_callHistory, &talq::CallHistory::readingChanged, this, [this]() { m_callsList->setReading(m_callHistory->reading()); });
    // Whose calls: known once the server has said who we are; signed out, nothing of them stays.
    const auto whose = [this]() {
        const bool in = m_auth->isLoggedIn();
        if (!in && !m_auth->isRestoringSession()) m_callLog->forget();
        const QString user = in ? m_auth->userId() : QString();
        m_callLog->setAccount(talq::accountScopeKey(m_auth->serverUrl(), user));
        m_callHistory->setUser(user);
        if (!in) showCalls(false);
        else if (callsShown()) m_callHistory->catchUp();
    };
    connect(m_auth, &AuthManager::loggedInChanged, this, whose);
    connect(m_auth, &AuthManager::userInfoChanged, this, whose);
    if (m_auth->isLoggedIn()) whose();
    m_listTitle = new talq::ElidedLabel(profileBar);
    static_cast<QHBoxLayout *>(profileBar->layout())->insertWidget(1, m_listTitle, 1);
    m_listTitle->hide();
    m_listFoot = new QWidget(sidebarCol);
    auto *footLayout = new QHBoxLayout(m_listFoot);
    footLayout->setContentsMargins(23, 6, 10, 10);
    footLayout->addStretch(1);
    sidebarLayout->addWidget(m_listFoot);
    m_listFoot->hide();
    connect(m_sidebar, &SidebarPainter::personClicked, this, &MainWindow::startChatWith);
    // Picked: a search is over, and the list that was opened for it closes when the mouse leaves.
    const auto picked = [this]() { m_listSearch = false; };
    connect(m_sidebar, &SidebarPainter::personClicked, this, picked);
    connect(m_sidebar, &SidebarPainter::conversationClicked, this, picked);
    connect(m_sidebar, &SidebarPainter::homeRequested, this, picked);

    // Re-declare who is on screen whenever the list changes. observe() dedupes,
    // clamps and skips anything still fresh, so this is cheap to call often.
    connect(m_conversations, &ConversationListModel::countChanged,
            this, &MainWindow::observeShiftUsers);

    m_sidebar->setOwnSlot(m_auth->slot());
    connect(m_sidebar, &SidebarPainter::otherChatClicked, this, [this](const QString &slot, const QString &token) {
        m_listSearch = false;
        if (m_otherAccounts && m_otherAccounts->needsSignIn(slot)) pickAccount(slot);
        else                                                       changeAccount(slot, token);
    });
    connect(m_sidebar, &SidebarPainter::otherChatMenuRequested, this,
            [this](const QString &slot, const QString &token, const QPoint &pos) {
        // What a chat's menu does is done by its own account: once it is on screen.
        const QSettings kept(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
        const QVector<talq::accounts::Account> all = talq::accounts::list(kept);
        QString name;
        for (const talq::accounts::Account &a : all)
            if (a.slot == slot) name = talq::accounts::tagName(a, all);
        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        connect(menu->addAction(tr("Open in %1").arg(name.replace(QLatin1Char('&'), QStringLiteral("&&")))), &QAction::triggered,
                this, [this, slot, token]() { changeAccount(slot, token); }, Qt::QueuedConnection);
        menu->popup(pos);
    });
    connect(m_searchField, &QLineEdit::textChanged, m_sidebar, &SidebarPainter::setFilterText);
    connect(m_sidebar, &SidebarPainter::conversationClicked, this,
            [this](const QString &token, const QString &name, const QString &userId, int convType,
                   const QString &status, const QString &statusMessage, const QString &statusIcon) {
        // #182: a click that opens ANOTHER room may move it to the topic holding its oldest unread
        // message once its topics are known (maybeOpenUnreadTopic). Clicking the room already open
        // changes nothing; any other way into a room (a notification, search, followed topics)
        // never arms this.
        if (token != m_activeConvToken) {
            m_topicPullToken = token;
            m_topicPullArmedMs = QDateTime::currentMSecsSinceEpoch();
        }
        onConversationSelected(token, name, userId, convType, status, statusMessage, statusIcon);
    });

    // ── Restore persisted sort / filter, sync menu checks, wire changes ──
    m_settings.beginGroup("Sidebar");
    int savedSort = m_settings.value("sortMode", SidebarPainter::SortRecent).toInt();
    int savedFilter = m_settings.value("filterMode", SidebarPainter::FilterAll).toInt();
    m_settings.endGroup();
    if (savedSort < SidebarPainter::SortRecent || savedSort > SidebarPainter::SortName)
        savedSort = SidebarPainter::SortRecent;
    if (savedFilter < SidebarPainter::FilterAll || savedFilter > SidebarPainter::FilterArchived)
        savedFilter = SidebarPainter::FilterAll;
    m_sidebar->setSortMode(savedSort);
    m_sidebar->setFilterMode(savedFilter);
    for (QAction *a : sortGroup->actions())
        if (a->data().toInt() == savedSort) a->setChecked(true);
    for (QAction *a : filterGroup->actions())
        if (a->data().toInt() == savedFilter) a->setChecked(true);

    // A pick in the funnel menu is a local change for settings sync (the menu and the Unread
    // button, toggleUnreadView, are the only local writers; both nudge).
    connect(sortGroup, &QActionGroup::triggered, this, [this](QAction *a) {
        applySortMode(a->data().toInt());
        noteSettingsChange("list_sort");
    });
    connect(filterGroup, &QActionGroup::triggered, this, [this](QAction *a) {
        applyFilterMode(a->data().toInt());
        noteSettingsChange("list_filter");
    });

    // Talk 24 tag filter, restored before the tag list arrives so the sidebar
    // opens already filtered instead of flashing the full list first. If the
    // tag turns out to have been deleted, refreshConversationTags() clears it.
    m_settings.beginGroup("Sidebar");
    const QString savedTag     = m_settings.value("tagFilter").toString();
    const QString savedTagName = m_settings.value("tagFilterName").toString();
    m_settings.endGroup();
    if (!savedTag.isEmpty()) {
        m_sidebar->setTagFilter(savedTag);
        m_sidebar->setTagFilterName(savedTagName);
    }
    // Grouping: Sidebar/groupMode (None / Tags / Folders) and the legacy
    // Sidebar/groupByTag bool that builds before folders wrote. A usable mode wins
    // when the bool is missing or agrees with it; when they DISAGREE the bool is
    // the newer choice (this build writes both together, so only an older build
    // can have changed one), see startupSidebarGroupMode. Only READ here:
    // nothing is written back until the user changes the mode, so someone who
    // never touches it leaves their settings exactly as they were. An absent
    // key, or one that does not parse as a number, is "missing".
    {
        std::optional<long long> storedMode;
        std::optional<bool> legacyGroupByTag;
        m_settings.beginGroup("Sidebar");
        if (m_settings.contains("groupMode")) {
            bool ok = false;
            const qlonglong n = m_settings.value("groupMode").toLongLong(&ok);
            if (ok)
                storedMode = n;
        }
        if (m_settings.contains("groupByTag"))
            legacyGroupByTag = m_settings.value("groupByTag").toBool();
        m_settings.endGroup();
        applyGroupMode(talq::startupSidebarGroupMode(storedMode, legacyGroupByTag),
                       /*persist*/ false);
    }

    // ── Sidebar folders ──
    // Local to this PC and account by default; nothing below talks to the Talk server. With the
    // opt-in folder sync switch on, m_folderSync (FolderSyncController) keeps a copy in the user's
    // own Nextcloud Files over WebDAV, never on the Talk server.
    // Every store change (attach, detach, each mutation) is pushed whole into
    // the sidebar, which skips an identical push, so the echo of its own header
    // click costs nothing. Each connect is made exactly once: buildChatPage()
    // runs once, from the constructor.
    connect(m_folders, &FolderStore::changed, this, &MainWindow::pushFoldersToSidebar);
    // A normal mutation is already on disk; this only matters after a failed
    // write. Context = the store, so no `this` capture is needed.
    connect(qApp, &QCoreApplication::aboutToQuit, m_folders, &FolderStore::flush);
    // loggedInChanged() carries no value, so read isLoggedIn(). No
    // isRestoringSession() early return here (the handler further down has
    // one): by the time setLoggedIn(true) runs the restore flag is already
    // false, and both serverUrl() and userId() are valid (AuthManager.cpp
    // fetchUserInfo sets m_userId before it calls setLoggedIn(true)).
    connect(m_auth, &AuthManager::loggedInChanged, this, [this]() {
        if (m_auth->isLoggedIn())
            attachFolders();
        else
            detachFolders();
    });
    // A folder header was clicked, or revealToken() opened one. LOCAL only:
    // deliberately not tagSectionToggled, whose handler below PUTs to the server.
    connect(m_sidebar, &SidebarPainter::folderToggled, this,
            [this](const QString &folderId, bool collapsed) {
        const talq::FolderResult r = folderId.isEmpty()
            ? m_folders->setOtherCollapsed(collapsed)       // empty id = the Other section
            : m_folders->setCollapsed(folderId, collapsed);
        if (talq::isRefusal(r)) {
            qInfo() << "folders: header toggle refused (result" << int(r) << ")";
            // The painter flipped its own copy before it told us; put the
            // store's truth back so the two cannot disagree.
            pushFoldersToSidebar();
        }
    });
    // A dragged row was dropped on a folder (empty id = on Other = take it out).
    connect(m_sidebar, &SidebarPainter::conversationDropped, this,
            [this](const QString &token, const QString &folderId) {
        const talq::FolderResult r = m_folders->assign(token, folderId);
        if (talq::isRefusal(r)) {
            // We are inside the OS drag-and-drop loop here; a modal box must
            // wait until it has unwound.
            QTimer::singleShot(0, this, [this, r]() {
                reportFolderResult(r, QString(), /*filing*/ true);
            });
        }
    });
    connect(m_sidebar, &SidebarPainter::folderContextMenuRequested,
            this, &MainWindow::showFolderHeaderMenu);
    // The same folders as the strip beside the icons.
    m_sidebar->setShownFolder(m_settings.value(QStringLiteral("Sidebar/shownFolder"),
                                               QLatin1String(SidebarPainter::kAllChats)).toString());
    m_stripRefresh.setSingleShot(true);      // the list says it on every unread message
    m_stripRefresh.setInterval(0);
    connect(&m_stripRefresh, &QTimer::timeout, this, &MainWindow::refreshFolderStrip);
    connect(m_sidebar, &SidebarPainter::folderCountsChanged, &m_stripRefresh, qOverload<>(&QTimer::start));
    connect(m_sidebar, &SidebarPainter::shownFolderChanged, this, [this]() {
        m_settings.setValue(QStringLiteral("Sidebar/shownFolder"), m_sidebar->shownFolder());
        refreshFolderStrip();
    });
    connect(m_folderStrip, &FolderStrip::picked, this, [this](const QString &id) {
        // Its chats open beside it, with their names; the same folder again closes them.
        const bool same = m_sidebar->shownFolder() == id && !m_callsWanted;
        showCalls(false);
        m_sidebar->setShownFolder(id);
        m_settings.setValue(QStringLiteral("Sidebar/shownFolder"), id);
        refreshFolderStrip();
        openList(!(same && m_listOpen));
        m_peekTicks = 0;
        m_peekTimer.start();
    });
    connect(m_folderStrip, &FolderStrip::menuRequested, this, &MainWindow::showFolderHeaderMenu);
    connect(m_folderStrip, &FolderStrip::dropped, m_sidebar, &SidebarPainter::conversationDropped);
    // Group by: None / Tags / Folders. The check state is recomputed whenever
    // the submenu opens, so it cannot go stale.
    connect(m_groupModeGroup, &QActionGroup::triggered, this, [this](QAction *a) {
        applyGroupMode(a->data().toInt(), /*persist*/ true);
    });
    connect(m_groupNewFolderAct, &QAction::triggered, this, &MainWindow::newFolderFromFunnel);
    connect(m_groupMenu, &QMenu::aboutToShow, this, &MainWindow::syncGroupByMenu);
    pushFoldersToSidebar();   // the sidebar exists now; starts empty
    // Unreachable today (main() constructs this window BEFORE it calls
    // auth.tryRestore(), and the restore is asynchronous, so a session is never
    // logged in yet), kept so a future reorder cannot silently leave a restored
    // session without folders.
    if (m_auth->isLoggedIn())
        attachFolders();

    // Collapsed state is per-user SERVER state (it follows you to other
    // devices), so a click on a section header has to be written back. The
    // painter has already applied it optimistically — this only persists it,
    // and a failure is logged rather than reverted: silently re-expanding a
    // section under the user's cursor is worse than a state that resyncs on
    // the next fetch.
    connect(m_sidebar, &SidebarPainter::tagSectionToggled, this,
            [this](const QString &tagId, bool collapsed) {
        if (tagId.startsWith(QLatin1Char('!')))
            return;   // client-computed pseudo-sections have no server row
        if (talq::isFolderId(tagId))
            return;   // a folder is local; its id must never reach the Talk server
        m_api->put(QStringLiteral("apps/spreed/api/v4/tags/%1/collapsed").arg(tagId),
                   QJsonObject{{QStringLiteral("collapsed"), collapsed}},
                   [tagId](bool ok, const QJsonObject &, int status) {
            if (!ok)
                qWarning() << "tags: could not persist collapsed state for"
                           << tagId << "(status" << status << ")";
        });
    });

    // Home button and clickable-logo → return to welcome screen

    connect(m_sidebar, &SidebarPainter::homeRequested, this, [this]() {
        // Home hides the composer, so a recording left running here kept the microphone open with
        // no control. Going Home leaves the room: the recording ends and goes where it started.
        endVoiceRecording(talq::voice::Place{});
        m_topicPullToken.clear();
        m_sidebar->setSelectedIndex(-1);
        if (m_chatPainter->selectionMode())
            m_chatPainter->exitSelectionMode();
        closeThread();
        // Drop topic-mode state. Otherwise the "All messages / General / …"
        // tab bar from the previous group chat stays visible over the welcome
        // screen until the user picks another conversation.
        updateTopicMode(false);
        // Clear the active conversation in the message model (empty token = no conversation)
        m_messages->setConversationToken(QString());
        // Leaving the room for Home is leaving it: its unsent text becomes its
        // draft exactly as on a switch to another room, BEFORE the token is
        // cleared. Home used to clear the token only, so the text stayed in the
        // hidden composer (and a draft restored earlier stayed in the map), and
        // either one blocked the automatic install until a room was opened.
        stashComposerDraftOnLeave();
        if (m_composer) m_composer->clearText();
        m_activeConvToken.clear();
        applyRoomGuards();   // no room open: nothing blocked, no bar
        syncHeaderCallOffer();   // and no call to join
        m_chatPainter->hide();
        if (m_composer) m_composer->hide();
        m_header->hide();
        showWelcome();
        if (m_updateBannerActive) {
            m_updateBanner->show();
            m_updateBanner->raise();
        }
    });
    connect(m_sidebar, &SidebarPainter::contextMenuRequested, this, [this](int modelIndex, int notifLevel, qreal, qreal) {
        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        const QString ctxToken = m_conversations->tokenAt(modelIndex);

        // The row's picture, large. A click on the row opens the chat, so the picture
        // itself has no click of its own here; this is where it is reached from the list.
        {
            const QModelIndex ix = m_conversations->index(modelIndex);
            const int convType = m_conversations->data(ix, ConversationListModel::TypeRole).toInt();
            const QString peerId = m_conversations->data(ix, ConversationListModel::ActorIdRole).toString();
            const QString convName = m_conversations->data(ix, ConversationListModel::DisplayNameRole).toString();
            QAction *pic = menu->addAction(tr("View picture"));
            connect(pic, &QAction::triggered, this, [this, convType, peerId, ctxToken, convName]() {
                if (convType == 1)
                    showPicture(false, peerId, convName);
                else
                    showPicture(true, ctxToken, convName);
            });
            menu->addSeparator();
        }

        // Mark as read: up to the last message the list shows (one that came since stays unread).
        // Offered while either number shows: the grey one can outlive the server's (muted topics).
        {
            Conversation room;
            if (m_api && m_conversations->conversationForToken(ctxToken, &room) && room.lastMessageId > 0
                && (room.unreadMessages > 0 || room.unreadMention
                    || m_conversations->mutedUnreadForToken(ctxToken) > 0)) {
                const int lastId = room.lastMessageId;
                QAction *readAct = menu->addAction(tr("Mark as read"));
                connect(readAct, &QAction::triggered, this, [this, ctxToken, lastId]() {
                    QJsonObject body;
                    body["lastReadMessage"] = lastId;
                    m_api->post("apps/spreed/api/v1/chat/" + ctxToken + "/read", body,
                        [this, ctxToken, lastId](bool ok, const QJsonObject &data, int) {
                            if (!ok || !m_conversations)
                                return;
                            m_conversations->applyReadAnswer(ctxToken, data, lastId);
                            // The muted topics' unread is counted from this device's seen points.
                            if (m_threads)
                                m_threads->markAllSeen(ctxToken, lastId);
                            m_conversations->topicsSeenChanged(ctxToken);
                        });
                });
                menu->addSeparator();
            }
        }

        // Favourite. TalQ already sorts favourites to the top, paints the dot,
        // gives them their own filter and section — it just could never SET
        // one, so a TalQ-only user had to open the web UI to pin a room.
        if (m_auth && m_auth->capabilities().supportsFavorites()) {
            const bool fav = m_conversations->favoriteAt(modelIndex);
            QAction *favAct = menu->addAction(fav ? tr("Remove from favourites")
                                                  : tr("Add to favourites"));
            connect(favAct, &QAction::triggered, this, [this, modelIndex, fav]() {
                m_conversations->setFavorite(modelIndex, !fav);
            });
        }

        // Breakout rooms. Moderator-only, group/public only, and only where the
        // server has them -- three gates, because each of them is a way this
        // would otherwise fail after the user had already committed to it.
        if (m_auth && m_auth->capabilities().supportsBreakoutRooms() && !ctxToken.isEmpty()) {
            const int t  = m_conversations->conversationTypeForToken(ctxToken);
            const int pt = m_conversations->participantTypeForToken(ctxToken);
            const bool mod = pt == RoomParticipant::Owner
                          || pt == RoomParticipant::Moderator
                          || pt == RoomParticipant::GuestModerator;
            if (mod && (t == 2 || t == 3)) {
                QAction *br = menu->addAction(tr("Breakout rooms…"));
                connect(br, &QAction::triggered, this, [this, ctxToken]() {
                    auto *dlg = new BreakoutRoomsDialog(m_api, ctxToken, this);
                    dlg->setAttribute(Qt::WA_DeleteOnClose);
                    dlg->show();
                });
            }
        }

        // Summarise the unread run. Offered only where the server actually has
        // an AI provider (the capability IS the availability check) and only
        // where there is something unread to summarise -- a summary of nothing
        // is a wasted round trip and a confusing empty dialog.
        if (m_auth && m_auth->capabilities().supportsChatSummary()) {
            // The RAW count: a muted chat that is not counted shows 0, but it can
            // still have something to summarise.
            const int unread = m_conversations->rawUnreadAt(modelIndex);
            if (unread > 0) {
                QAction *sum = menu->addAction(tr("Summarise what I missed"));
                connect(sum, &QAction::triggered, this, [this, ctxToken, modelIndex]() {
                    const int lastRead = m_conversations->lastReadMessageForToken(ctxToken);
                    auto *dlg = new ChatSummaryDialog(m_api, ctxToken,
                                                      qMax(1, lastRead), PainterTheme(m_themeId, m_fontScale), this);
                    dlg->setAttribute(Qt::WA_DeleteOnClose);
                    dlg->show();
                });
            }
        }

        // Archive: keep the conversation and its history, take it out of the
        // list. The answer to rooms a user is neither in nor willing to leave.
        if (m_auth && m_auth->capabilities().supportsArchivedConversations()) {
            const bool arch = m_conversations->archivedAt(modelIndex);
            QAction *archAct = menu->addAction(arch ? tr("Unarchive") : tr("Archive"));
            connect(archAct, &QAction::triggered, this, [this, modelIndex, arch]() {
                m_conversations->setArchived(modelIndex, !arch);
            });
        }
        // Important: an archived conversation stops notifying, EXCEPT when it
        // is marked important -- which is the only way to archive something
        // noisy without going deaf to the one thing that matters in it.
        if (m_auth && m_auth->capabilities().supportsImportantConversations()) {
            const bool imp = m_conversations->importantAt(modelIndex);
            QAction *impAct = menu->addAction(imp ? tr("Not important")
                                                  : tr("Mark as important"));
            connect(impAct, &QAction::triggered, this, [this, modelIndex, imp]() {
                m_conversations->setImportant(modelIndex, !imp);
            });
        }

        // Notifications. Until 0.65.3 this was a single Mute/Unmute that only
        // ever sent level 0 or 3 — so "mentions only" (level 2), the setting a
        // power user in a busy room actually wants, was unreachable even
        // though ApiClient and the model had always handled it.
        if (m_auth && m_auth->capabilities().supportsNotificationLevels()) {
            QMenu *notif = menu->addMenu(tr("Notifications"));
            struct Level { int value; const char *label; };
            // Talk's levels: 0 default, 1 always, 2 mention-only, 3 never.
            const Level levels[] = {
                {0, QT_TR_NOOP("Default")},
                {1, QT_TR_NOOP("All messages")},
                {2, QT_TR_NOOP("Mentions only")},
                {3, QT_TR_NOOP("Never")},
            };
            for (const Level &l : levels) {
                QAction *a = notif->addAction(tr(l.label));
                a->setCheckable(true);
                a->setChecked(notifLevel == l.value);
                connect(a, &QAction::triggered, this, [this, modelIndex, v = l.value]() {
                    m_conversations->setNotificationLevel(modelIndex, v);
                });
            }
            // Ringing is a separate switch from the chat level, deliberately:
            // a room can be on mentions-only and still ring for calls.
            if (m_auth->capabilities().supportsNotificationCalls()) {
                notif->addSeparator();
                const bool ring = m_conversations->notificationCallsAt(modelIndex);
                QAction *ringAct = notif->addAction(tr("Ring me for calls here"));
                ringAct->setCheckable(true);
                ringAct->setChecked(ring);
                connect(ringAct, &QAction::triggered, this, [this, modelIndex, ring]() {
                    m_conversations->setNotificationCalls(modelIndex, !ring);
                });
            }
        } else {
            // Older server: keep the 0.64 binary toggle exactly as it was.
            auto *action = menu->addAction(notifLevel == 3 ? tr("Unmute") : tr("Mute"));
            connect(action, &QAction::triggered, this, [this, modelIndex, notifLevel]() {
                int newLevel = (notifLevel == 3) ? 0 : 3;
                m_conversations->setNotificationLevel(modelIndex, newLevel);
            });
        }

        // A chat's own sound (#187, core/ChatSoundLogic.h). Kept on this PC only, so it needs nothing
        // from the server and sits outside the capability gate above. Only for chats someone else
        // writes in (one-to-one, group, public).
        if (m_notifications && !ctxToken.isEmpty()) {
            const int soundChatType = m_conversations->conversationTypeForToken(ctxToken);
            if (talq::chatsound::offersChatSound(soundChatType)) {
                QMenu *soundMenu = menu->addMenu(tr("Chat sound"));
                // Written by a newer TalQ on this PC, or no account attached yet: shown, not changed
                // from here (a pick would not be kept).
                soundMenu->setEnabled(m_notifications->chatSoundsAttached()
                                      && !m_notifications->chatSoundsReadOnly());
                // "Default" is ticked only when the chat has no entry. An entry this build does not
                // have (a newer TalQ's tone) ticks nothing, and picking Default removes it.
                const QString current = m_notifications->chatSound(ctxToken);
                auto *soundGroup = new QActionGroup(soundMenu);
                auto addSound = [this, soundMenu, soundGroup, ctxToken, current]
                                (const QString &id, const QString &label) {
                    QAction *a = soundMenu->addAction(label);
                    a->setCheckable(true);
                    a->setChecked(id == current);
                    a->setActionGroup(soundGroup);
                    connect(a, &QAction::triggered, this, [this, ctxToken, current, id]() {
                        if (id == current || !m_notifications)
                            return;   // the one already ticked: nothing to do
                        m_notifications->setChatSound(ctxToken, id);
                        m_notifications->playSound(id);   // a tone auditions once; None, System default and Default stay quiet
                    });
                };
                addSound(QString(), tr("Default (%1)").arg(NotificationManager::soundLabel(
                                        m_notifications->defaultSoundForChat(soundChatType))));
                soundMenu->addSeparator();
                addSound(QStringLiteral("none"), tr("None"));
                addSound(QStringLiteral("system"), tr("System default"));
                soundMenu->addSeparator();
                for (const auto &t : NotificationManager::bundledTones())
                    addSound(t.first, t.second);
            }
        }

        // Start a call straight from the list — TalQ's answer to Talk 24's
        // "call from anywhere" avatar-menu entry. That feature adds no API of
        // its own (it is a web-UI integration onto a ?callUser=…#direct-call
        // URL), so the equivalent here is simply the existing call path
        // reachable one right-click earlier instead of only from the open
        // conversation's header.
        //
        // ⚠ Gated on canStartCall as well. Talk decides per room whether THIS
        // user may start a call (the room's `start-call-flag` setting plus the
        // user's participant type) and sends the answer on the conversation.
        // 0.65.1 shipped this action without reading it, so in a room where
        // only moderators may start calls the entry was offered to everyone
        // and the resulting 403 fell into the generic join-failure branch with
        // no explanation. Offering an action that cannot work is worse than
        // not offering it.
        if (!ctxToken.isEmpty() && m_callManager->callsAvailable()
            && m_callManager->callToken().isEmpty()
            && m_conversations->canStartCallForToken(ctxToken)) {
            menu->addSeparator();
            QAction *callAct = menu->addAction(tr("Call"));
            connect(callAct, &QAction::triggered, this, [this, ctxToken]() {
                // Open the conversation first: the call UI reads the active
                // conversation for the peer's name and avatar, and starting a
                // call into a room the window is not showing leaves the call
                // screen labelled with whatever was open before.
                openConversation(ctxToken);
                QTimer::singleShot(250, this, [this, ctxToken]() {
                    startVoiceCall(ctxToken);
                });
            });
        }

        // Talk 24: assign tags to this conversation. Adds nothing to the menu
        // on a server without `conversation-tags`, so the 0.64 menu is intact.
        populateTagAssignMenu(menu, ctxToken);
        // Local folders: not gated on any server capability.
        populateFolderAssignMenu(menu, ctxToken);
        menu->popup(QCursor::pos());
    });

    m_sidebarHost->setMinimumWidth(200);
    m_sidebarHost->setMaximumWidth(500);

    // ── Topics: the column beside the messages, and the same list opened from the bar ──
    m_topicColumn = new TopicListPanel(TopicListPanel::Mode::Column, m_chatPage);
    m_topicColumn->setMinimumWidth(talq::topicview::kColumnMin);
    m_topicColumn->setMaximumWidth(talq::topicview::kColumnMax);
    m_topicColumn->hide();
    m_topicPopup = new TopicListPanel(TopicListPanel::Mode::Popup, this);
    for (TopicListPanel *list : {m_topicColumn, m_topicPopup}) {
        list->setModel(m_threads);
        list->setTheme(m_themeId);
        connect(list, &TopicListPanel::topicChosen, this, &MainWindow::topicPicked);
        connect(list, &TopicListPanel::newTopicRequested, this, &MainWindow::createNewTopic);
        connect(list, &TopicListPanel::keepOpenRequested, this, &MainWindow::setTopicColumnWanted);
        connect(list, &TopicListPanel::listViewRequested, this, [this]() {
            talq::topicview::setViewFor(m_settings, m_activeConvToken, talq::topicview::View::List);
            applyTopicView();
        });
        connect(list, &TopicListPanel::subscribedTopicsRequested, this, &MainWindow::showFollowedTopics);
        connect(list, &TopicListPanel::searchLeft, this, [this]() { if (m_composer) m_composer->setFocus(); });
    }
    connect(m_threads, &ThreadListModel::topicRenameFinished, this,
            [this](int threadId, const QString &title, bool ok) {
        if (!ok) {
            QMessageBox::information(this, tr("Rename topic"),
                tr("The topic could not be renamed. Only the person who started it and the chat's "
                   "moderators can do that."));
            return;
        }
        if (threadId != m_activeThreadId) return;
        // The open topic: its name is also in the header and in the message field.
        m_activeThreadTitle = talq::topicLabel(title);
        m_header->setActiveThreadTitle(m_activeThreadTitle);
        m_composer->setTopicName(m_activeThreadTitle);
    });

    // ── Chat area ──
    auto *chatCol = new QWidget(m_chatPage);
    auto *chatLayout = new QVBoxLayout(chatCol);
    chatLayout->setContentsMargins(0, 0, 0, 0);
    chatLayout->setSpacing(0);

    m_header = new HeaderPainter(chatCol);
    m_header->setTheme(m_themeId);
    m_header->setApi(m_api);
    m_header->setSignaling(m_signaling);
    m_header->setShiftStatus(m_auth->slot().isEmpty() ? m_shiftStatus : nullptr);
    chatLayout->addWidget(m_header);

    // Topic tabs (compact horizontal strip below the header).
    m_topicTabBar = new TopicTabBar(chatCol);
    m_topicTabBar->setModel(m_threads);
    // "Count muted chats and topics" (Settings > Notifications): whether a silenced topic's number is
    // in the unread colour or grey. The same switch as for a muted chat; off by default.
    if (m_notifications) {
        const auto apply = [this]() {
            const bool on = m_notifications->countMutedChats();
            m_topicTabBar->setCountMuted(on);
            m_topicColumn->setCountMuted(on);
            m_topicPopup->setCountMuted(on);
        };
        apply();
        connect(m_notifications, &NotificationManager::countMutedChatsChanged, m_topicTabBar, apply);
    }
    // Followed topics across every conversation. Opening one has to do BOTH
    // halves -- switch conversation and then select the topic -- or the list is
    // just another place to look rather than a way to get there.
    // The server moved us into a breakout room. Follow it: the move has already
    // happened server-side, so a client that stays put is simply showing the
    // wrong conversation -- which is exactly what TalQ did before 0.65.4.
    connect(m_signaling, &SignalingClient::switchedToRoom, this,
            [this](const QString &token) {
        if (token.isEmpty() || token == m_activeConvToken) return;
        // Refresh first: a breakout room is brand new, so the sidebar has never
        // heard of it and openConversation would have nothing to select.
        m_conversations->refresh();
        QTimer::singleShot(600, this, [this, token]() { openConversation(token); });
    });

    connect(m_topicTabBar, &TopicTabBar::subscribedTopicsRequested, this, &MainWindow::showFollowedTopics);
    m_topicTabBar->setTheme(m_themeId);   // bug 10 — theme the chips from PainterTheme
    chatLayout->addWidget(m_topicTabBar);
    // A chip clicked by the user: the user picked the tab, so the room no longer moves by itself (#182).
    connect(m_topicTabBar, &TopicTabBar::threadSelected, this, &MainWindow::topicPicked);
    connect(m_topicTabBar, &TopicTabBar::allMessagesSelected, this, [this]() { topicPicked(0, QString()); });
    connect(m_topicTabBar, &TopicTabBar::listRequested, this, &MainWindow::openTopicList);
    connect(m_topicTabBar, &TopicTabBar::newTopicRequested,
            this, &MainWindow::createNewTopic);

    connect(m_header, &HeaderPainter::backClicked, this, &MainWindow::closeThread);
    connect(m_header, &HeaderPainter::audioCallClicked, this, [this]() {
        m_callManager->setRemotePeerInfo(m_header->conversationName(), m_header->conversationUserId());
        m_callManager->startCall(m_messages->conversationToken(), false);
    });
    connect(m_header, &HeaderPainter::videoCallClicked, this, [this]() {
        m_callManager->setRemotePeerInfo(m_header->conversationName(), m_header->conversationUserId());
        m_callManager->startCall(m_messages->conversationToken(), true);
    });

    // ── Home: the painted night with what waits and how things are (HomeScene) ──
    m_home = new talq::HomeScene(chatCol);
    chatLayout->addWidget(m_home, 1);
    connect(m_signaling, &SignalingClient::connectedChanged, this,
            &MainWindow::refreshHome, Qt::UniqueConnection);
    connect(m_push, &PushClient::connectedChanged, this,
            &MainWindow::refreshHome, Qt::UniqueConnection);
    connect(m_signaling, &SignalingClient::signalingRttChanged, this,
            &MainWindow::refreshHome, Qt::UniqueConnection);
    connect(m_signaling, &SignalingClient::connectedChanged, this,
            &MainWindow::refreshConnectionHealth, Qt::UniqueConnection);
    // The list changes in bursts; home follows once it rests.
    m_homeTimer.setSingleShot(true);
    m_homeTimer.setInterval(150);
    connect(&m_homeTimer, &QTimer::timeout, this, &MainWindow::refreshHomeChats);
    const auto listChanged = [this]() { if (m_home->isVisible()) m_homeTimer.start(); };
    connect(m_conversations, &QAbstractItemModel::dataChanged, this, listChanged);
    connect(m_conversations, &QAbstractItemModel::modelReset, this, listChanged);
    connect(m_conversations, &QAbstractItemModel::rowsInserted, this, listChanged);
    connect(m_conversations, &QAbstractItemModel::rowsRemoved, this, listChanged);
    connect(m_conversations, &ConversationListModel::countChanged, this, [this]() { m_homeListKnown = true; });
    m_home->onOpenChat = [this](const QString &token) { openConversation(token); };
    m_home->onShown = [this]() { refreshHome(); };
    m_home->onShowUnread = [this]() {
        if (m_sidebar->filterMode() != SidebarPainter::FilterUnread) toggleUnreadView();
        m_sidebar->setFocus();   // the list shows them now, or did already
    };
    m_home->onAbout = [this]() { (new CodenameAboutDialog(PainterTheme(m_themeId, m_fontScale), this))->show(); };
    m_home->onWhatsNew = [this]() {
        QFile f(QStringLiteral(":/docs/CHANGELOG.md"));
        showReleaseNotes(f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : tr("Release notes unavailable."));
    };
    m_home->onFeedback = []() { QDesktopServices::openUrl(QUrl(QStringLiteral("https://github.com/kalinbogatzevski/talq-desktop/issues/new"))); };
    m_home->onStar = []() { QDesktopServices::openUrl(QUrl(QStringLiteral("https://github.com/kalinbogatzevski/talq-desktop"))); };
    m_home->onPlanetAction = [this](int planet) {
        if (planet == talq::HomeScene::Server) m_conversations->refresh();   // asks the server at once
        else if (planet == talq::HomeScene::Notifications) {
            openSettings();
            m_settingsDialog->selectNotifications();
            m_settingsDialog->exec();
            refreshHome();
        }
        else if (planet == talq::HomeScene::Fifth && !CtiService::serverUrl().isEmpty()) openSettingsToPhone();
        else if (planet == talq::HomeScene::Fifth)                                   m_home->onWhatsNew();
    };
    m_home->onPictureNeeded = [this](const QString &token) {
        const QString path = talq::avatarpaths::roomPath(token, QDateTime::currentSecsSinceEpoch());
        if (path.isEmpty()) return;
        if (!m_api->isAuthenticated()) { m_home->pictureFailed(token); return; }   // between two accounts
        QNetworkReply *reply = m_api->getAbsoluteUrl(path, 20'000);
        connect(reply, &QNetworkReply::finished, this, [this, reply, token]() {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) { m_home->pictureFailed(token); return; }
            QBuffer buffer;
            buffer.setData(reply->readAll());
            buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer);
            if (reader.format().startsWith("svg"))
                reader.setScaledSize(talq::avatarpaths::rasterSizeForVector(reader.size(), 128));
            m_home->setPicture(token, reader.read());
        });
    };
    applyOrgLook();
    refreshHome();

    // Give MessageListModel access to ConversationListModel so it can snapshot
    // the per-user lastReadMessage on conversation switch (for the unread divider).
    m_messages->setConversationListModel(m_conversations);

    // Chat content (hidden until conversation selected)
    m_chatPainter = new ChatPainter(chatCol);
    m_chatPainter->setModel(m_messages);
    m_audio = new AudioPlayer(this);
    m_chatPainter->setAudioPlayer(m_audio);
    connect(m_audio, &AudioPlayer::failed, this,
            [this](int, const QString &reason) {
        // A voice message that does nothing when clicked is the exact defect
        // this feature removes. If it cannot play, say why.
        QMessageBox::warning(this, tr("Cannot play audio"), reason);
    });
    setupVideo();
    // A voice card's bars come from the clip itself, fetched into the same
    // cache the player plays from, so playing it afterwards downloads nothing.
    m_chatPainter->waveforms()->setFetcher(
        [this](int fileId, const QString &fileName, qint64 maxBytes,
               std::function<void(const QString &)> done) {
            fetchAudioQuietly(fileId, fileName, maxBytes, std::move(done));
        });
    m_chatPainter->setMyUserId(m_auth->userId());
    m_chatPainter->setVoiceAccount(talq::accountScopeKey(m_auth->serverUrl(), m_auth->userId()));
    m_chatPainter->setSignaling(m_signaling);
    m_chatPainter->setTheme(m_themeId);
    // The same store SettingsDialog writes it to (and the theme lives in).
    m_chatPainter->setChatPattern(ChatPattern::fromId(
        m_settings.value(ChatPattern::settingsKey()).toString()));
    m_chatPainter->setFontScale(m_fontScale);
    m_chatPainter->setLinkPreviewsEnabled(m_linkPreviews);
    m_chatPainter->hide();
    chatLayout->addWidget(m_chatPainter, 1);

    // ── Connection-status strip (compact "Connecting…"; restyleChrome) ──
    // Deliberately quiet: a thin, centred, muted bar — NOT an alarming error
    // panel — so it reads as "reconnecting in the background." It never grabs
    // focus or disables a widget, so the cached chat list + history stay fully
    // usable while offline.
    m_offlineBanner = new QWidget(chatCol);
    m_offlineBanner->setObjectName("offlineRoot");
    m_offlineBanner->hide();
    m_offlineBanner->setFixedHeight(26);
    auto *offLay = new QHBoxLayout(m_offlineBanner);
    offLay->setContentsMargins(12, 0, 12, 0);
    offLay->setSpacing(0);
    m_offlineLabel = new QLabel(m_offlineBanner);
    m_offlineLabel->setObjectName("offlineLabel");
    m_offlineLabel->setAlignment(Qt::AlignCenter);
    m_offlineLabel->setText(tr("Connecting…"));
    offLay->addWidget(m_offlineLabel, 1);
    chatLayout->insertWidget(0, m_offlineBanner);

    // ── Connection-health warning strip (restyleChrome) ────────────────────
    // Lives in the chat column, not on the Home board, because the Home board
    // is hidden the instant a conversation is opened -- which is where a user
    // spends the entire day, and is exactly how a dead screen-pop went
    // unnoticed for weeks. Amber, never red: this is "something is broken and
    // you should tell someone", not "stop what you are doing".
    m_healthBanner = new QWidget(chatCol);
    m_healthBanner->setObjectName("healthRoot");
    m_healthBanner->hide();
    auto *hlthLay = new QHBoxLayout(m_healthBanner);
    hlthLay->setContentsMargins(12, 8, 8, 8);
    hlthLay->setSpacing(8);
    m_healthLabel = new QLabel(m_healthBanner);
    m_healthLabel->setObjectName("healthLabel");
    m_healthLabel->setWordWrap(true);
    hlthLay->addWidget(m_healthLabel, 1);
    m_healthAction = new QPushButton(tr("Open settings"), m_healthBanner);
    m_healthAction->setObjectName("healthAction");
    m_healthAction->setCursor(Qt::PointingHandCursor);
    connect(m_healthAction, &QPushButton::clicked, this, &MainWindow::openSettingsToPhone);
    hlthLay->addWidget(m_healthAction, 0);
    m_healthClose = new QPushButton(QStringLiteral("✕"), m_healthBanner);
    m_healthClose->setObjectName("healthClose");
    m_healthClose->setCursor(Qt::PointingHandCursor);
    m_healthClose->setFixedWidth(24);
    m_healthClose->setToolTip(tr("Hide until this is fixed or TalQ restarts"));
    connect(m_healthClose, &QPushButton::clicked, this, [this]() {
        // Dismiss THIS fault, not warnings in general: if the fault changes
        // (or comes back after being fixed) the user is told again. A close
        // button that silences the next, different problem would recreate the
        // silence this strip exists to end.
        m_healthDismissedKey = m_healthKey;
        if (m_healthBanner) m_healthBanner->hide();
    });
    hlthLay->addWidget(m_healthClose, 0);
    chatLayout->insertWidget(0, m_healthBanner);

    // Crossing the age threshold emits no signal of its own, so poll. 20s is
    // far cheaper than the fault it catches and never races the 2-minute gate.
    m_healthPollTimer.setInterval(20000);
    connect(&m_healthPollTimer, &QTimer::timeout, this, &MainWindow::refreshConnectionHealth);
    m_healthPollTimer.start();

    // Animate the trailing dots (common chat apps cycle "Connecting" with 1–3 dots) so
    // the strip reads as actively working, not stuck. Runs only while offline.
    m_offlineAnimTimer.setInterval(450);
    connect(&m_offlineAnimTimer, &QTimer::timeout, this, [this]{
        if (!m_offlineLabel) return;
        m_offlineDots = (m_offlineDots % 3) + 1;
        m_offlineLabel->setText(tr("Connecting") + QString(m_offlineDots, QChar(u'.')));
    });

    // React to live reachability changes from the REST layer (the
    // authoritative "server connection working" signal).
    connect(m_api, &ApiClient::serverReachabilityChanged, this,
            &MainWindow::onServerReachabilityChanged, Qt::UniqueConnection);
    // Reflect whatever state the ApiClient already holds (e.g. it went offline
    // before the chat page was built).
    if (m_api && !m_api->isServerReachable())
        onServerReachabilityChanged(false);

    // ── Auto-update banner (prominent; styled by restyleChrome from tokens) ──
    m_updateBanner = new QWidget(chatCol);
    m_updateBanner->setObjectName("ubRoot");
    m_updateBanner->hide();
    m_updateBanner->setFixedHeight(52);
    auto *ubLay = new QHBoxLayout(m_updateBanner);
    ubLay->setContentsMargins(18, 6, 12, 6);
    ubLay->setSpacing(12);

    auto *ubGlyph = new QLabel(QStringLiteral(""), m_updateBanner);  // download
    ubGlyph->setObjectName("ubGlyph");
    ubLay->addWidget(ubGlyph);

    m_updateLabel = new QLabel(m_updateBanner);
    m_updateLabel->setObjectName("ubLabel");
    m_updateLabel->setTextFormat(Qt::RichText);
    ubLay->addWidget(m_updateLabel, 1);

    m_updateProgress = new QProgressBar(m_updateBanner);
    m_updateProgress->setObjectName("ubProgress");
    m_updateProgress->setRange(0, 100);
    m_updateProgress->setFixedWidth(200);
    m_updateProgress->hide();
    ubLay->addWidget(m_updateProgress);

    m_updateWhatsNewBtn = new QPushButton(tr("What's new"), m_updateBanner);
    m_updateWhatsNewBtn->setObjectName("ubGhost");
    m_updateWhatsNewBtn->setFlat(true);
    m_updateWhatsNewBtn->setCursor(Qt::PointingHandCursor);
    ubLay->addWidget(m_updateWhatsNewBtn);

    m_updateInstallBtn = new QPushButton(tr("Install now"), m_updateBanner);
    m_updateInstallBtn->setObjectName("ubInstall");
    m_updateInstallBtn->setCursor(Qt::PointingHandCursor);
    ubLay->addWidget(m_updateInstallBtn);

    m_updateLaterBtn = new QPushButton(tr("Later"), m_updateBanner);
    m_updateLaterBtn->setObjectName("ubGhost");
    m_updateLaterBtn->setFlat(true);
    m_updateLaterBtn->setCursor(Qt::PointingHandCursor);
    ubLay->addWidget(m_updateLaterBtn);

    m_updateCloseBtn = new QPushButton(QStringLiteral("\u2715"), m_updateBanner);
    m_updateCloseBtn->setObjectName("ubClose");
    m_updateCloseBtn->setFlat(true);
    m_updateCloseBtn->setFixedSize(26, 26);
    m_updateCloseBtn->setCursor(Qt::PointingHandCursor);
    ubLay->addWidget(m_updateCloseBtn);

    chatLayout->insertWidget(0, m_updateBanner);

    buildSearchBar(chatCol);

    // Upload progress bar
    m_uploadBar = new QWidget(chatCol);
    m_uploadBar->setObjectName(QStringLiteral("uploadBar"));
    m_uploadBar->setFixedHeight(36);   // surface from restyleChrome (theme)
    m_uploadBar->hide();
    auto *uploadOuterLayout = new QVBoxLayout(m_uploadBar);
    uploadOuterLayout->setContentsMargins(0, 0, 0, 0);
    uploadOuterLayout->setSpacing(0);

    auto *uploadRow = new QWidget(m_uploadBar);
    auto *uploadLayout = new QHBoxLayout(uploadRow);
    uploadLayout->setContentsMargins(16, 6, 16, 4);
    uploadLayout->setSpacing(8);
    auto *clipIcon = new QLabel(QStringLiteral("\U0001F4CE"), uploadRow);
    clipIcon->setStyleSheet("font-size: 14px; background: transparent;");
    uploadLayout->addWidget(clipIcon);
    m_uploadLabel = new QLabel(uploadRow);
    m_uploadLabel->setProperty("role", "secondary");
    m_uploadLabel->setStyleSheet("font-size: 12px; background: transparent;");
    uploadLayout->addWidget(m_uploadLabel, 1);
    auto *percentLabel = new QLabel(uploadRow);
    percentLabel->setProperty("role", "success");
    percentLabel->setStyleSheet("font-size: 12px; font-weight: 600; background: transparent;");
    uploadLayout->addWidget(percentLabel);
    uploadOuterLayout->addWidget(uploadRow, 1);

    // Accent progress line (themed in restyleChrome via #uploadProgress).
    m_uploadProgress = new QWidget(m_uploadBar);
    m_uploadProgress->setObjectName(QStringLiteral("uploadProgress"));
    m_uploadProgress->setGeometry(0, 34, 0, 2);

    chatLayout->addWidget(m_uploadBar);

    connect(m_messages, &MessageListModel::uploadProgressChanged, this, [this, percentLabel]() {
        double progress = m_messages->uploadProgress();
        // A file the app sends by itself (the debug log) shows nothing in any chat.
        if (progress < 0 || m_messages->uploadIsQuiet()) {
            m_uploadBar->hide();
            return;
        }
        m_uploadBar->show();
        // "report.pdf (2 of 5)" while a batch is uploading, one file after another.
        m_uploadLabel->setText(m_messages->uploadBatchTotal() > 1
            ? tr("%1 (%2 of %3)").arg(m_messages->uploadFileName())
                                 .arg(m_messages->uploadBatchIndex())
                                 .arg(m_messages->uploadBatchTotal())
            : m_messages->uploadFileName());
        percentLabel->setText(QStringLiteral("%1%").arg(qRound(progress * 100)));
        // Use the full upload bar width for the progress line
        int barW = qRound(m_uploadBar->width() * qMax(0.0, progress));
        m_uploadProgress->setGeometry(0, m_uploadBar->height() - 2, barW, 2);
    });

    m_composer = new ComposerWidget(chatCol);
    m_composer->setSignaling(m_signaling);
    m_composer->setMessageModel(m_messages);
    m_composer->hide();

    // Talk 25: a classified room that a call has put on the deletion list says
    // so, right above the box the user types in, and a moderator can keep it
    // from here. Hidden for every other room (applyRoomGuards decides).
    m_roomNoticeBar = new QWidget(chatCol);
    m_roomNoticeBar->setObjectName("rnRoot");
    m_roomNoticeBar->hide();
    auto *rnLay = new QHBoxLayout(m_roomNoticeBar);
    rnLay->setContentsMargins(18, 8, 12, 8);
    rnLay->setSpacing(12);
    m_roomNoticeLabel = new QLabel(m_roomNoticeBar);
    m_roomNoticeLabel->setObjectName("rnLabel");
    m_roomNoticeLabel->setWordWrap(true);
    rnLay->addWidget(m_roomNoticeLabel, 1);
    m_roomNoticeKeepBtn = new QPushButton(tr("Keep this conversation"), m_roomNoticeBar);
    m_roomNoticeKeepBtn->setObjectName("rnKeep");
    m_roomNoticeKeepBtn->setCursor(Qt::PointingHandCursor);
    rnLay->addWidget(m_roomNoticeKeepBtn);
    connect(m_roomNoticeKeepBtn, &QPushButton::clicked, this, [this]() {
        const QString token = m_activeConvToken;
        if (token.isEmpty()) return;
        m_roomNoticeKeepBtn->setEnabled(false);
        m_api->keepClassifiedRoom(token, this, [this, token](bool ok, const QString &code) {
            m_roomNoticeKeepBtn->setEnabled(true);
            if (token != m_activeConvToken) return;   // the user moved on
            if (!ok) {
                qWarning() << "keep classified room refused:" << token << code;
                // The code is a machine word: it went into this line raw until 2026-11. The
                // route's only coded refusal is "object-type" (nothing queued to keep); its 403
                // (not a moderator) carries no code.
                m_roomNoticeLabel->setText(code == QLatin1String("object-type")
                    ? tr("This conversation is not queued for deletion, so there is nothing to keep.")
                    : tr("Could not keep this conversation. Open the conversation "
                         "info to try again, or ask a moderator."));
                return;
            }
            m_roomNoticeBar->hide();
            m_conversations->refresh();   // the room now reports classified_persist
        });
    });
    chatLayout->addWidget(m_roomNoticeBar);
    chatLayout->addWidget(m_composer);
    // Every refresh ends in countChanged (in place or by reset).
    connect(m_conversations, &ConversationListModel::countChanged,
            this, &MainWindow::applyRoomGuards);
    // A call starting or ending in the open room arrives with a list refresh.
    // Each also counts down the lists that cannot know yet that our own call
    // there has ended (m_endedCallToken, see syncHeaderCallOffer).
    connect(m_conversations, &ConversationListModel::countChanged, this, [this]() {
        if (!m_endedCallToken.isEmpty() && m_endedCallListsToSkip >= 0) {
            if (m_endedCallListsToSkip == 0) m_endedCallToken.clear();
            else --m_endedCallListsToSkip;
        }
        syncHeaderCallOffer();
    });

    // Restore the saved zoom through the SAME path a manual zoom uses, now
    // that both the chat painter and composer exist. Previously only the
    // chat painter got m_fontScale at startup (line ~577); the composer
    // stayed at 1.0 until the user pressed a zoom shortcut again.
    applyFontScale(m_fontScale);

    // ── Voice messages ──
    // Three owners, one step each: the recorder owns the microphone and the
    // file, the composer owns the button and the readout, the model owns the
    // upload. None of them knows about more than its own step.
    m_recorder = new VoiceRecorder(this);
    connect(m_recorder, &VoiceRecorder::stateChanged, this, [this]() {
        m_composer->setRecordingState(m_recorder->isRecording());
    });
    connect(m_recorder, &VoiceRecorder::tick, this, [this]() {
        m_composer->setRecordingElapsed(m_recorder->elapsedMs());
    });
    connect(m_recorder, &VoiceRecorder::failed, this, [this](const QString &reason) {
        m_composer->setRecordingState(false);
        // A failure found by a STOP (nothing recorded, a muted mic) can come from inside a room
        // switch or Home, which end a recording: a modal box there runs a nested event loop in
        // which a sidebar refresh can re-enter the switch. Say it from the event loop instead.
        if (m_voiceStopping) {
            QTimer::singleShot(0, this, [this, reason]() {
                QMessageBox::warning(this, tr("Recording failed"), reason);
            });
            return;
        }
        QMessageBox::warning(this, tr("Recording failed"), reason);
    });
    connect(m_recorder, &VoiceRecorder::finished, this,
            [this](const QString &path, qint64 durationMs) {
        // A recording goes where it was STARTED, never to whatever is open when it ends
        // (VoiceRoomPolicy.h). stop() is called only from endVoiceRecording, which says what
        // will be on screen once it is done; the fallback is only for safety.
        const talq::voice::Place openNow = m_voiceStopping
            ? m_voiceOpenAtStop
            : talq::voice::Place{m_activeConvToken, m_messages ? m_messages->threadId() : 0};
        const talq::voice::Route route = talq::voice::routeFinished(
            durationMs, m_voiceStart, openNow,
            talq::voice::startRoomPresent(listedConversationTokens(), m_voiceStart.token));
        switch (route) {
        case talq::voice::Route::Drop:
        case talq::voice::Route::DiscardAndSay:
            QFile::remove(path);
            break;
        case talq::voice::Route::Send:
        case talq::voice::Route::SendAndSay:
            m_messages->sendVoiceMessage(path, m_voiceStart.token, m_voiceStart.threadId);
            break;
        }
        qInfo() << "Voice message:" << durationMs / 1000 << "s recording,"
                << (route == talq::voice::Route::Drop            ? "under a second, dropped"
                    : route == talq::voice::Route::DiscardAndSay ? "start room gone, discarded"
                    : route == talq::voice::Route::SendAndSay    ? "sent to its start room (not the one on screen)"
                                                                 : "sent")
                << "-- room" << m_voiceStart.token << "topic" << m_voiceStart.threadId;
        sayVoiceRoute(route);
    });
    // Keep the recorder on whatever microphone the user has chosen, and follow
    // them if they change it in Settings mid-session. Read at record time as
    // well, below, so a device selected while this window was already built is
    // never missed.
    connect(m_deviceManager, &MediaDeviceManager::selectedChanged, this, [this]() {
        m_recorder->setInputDevice(m_deviceManager->selectedInputDeviceId());
    });
    m_recorder->setInputDevice(m_deviceManager->selectedInputDeviceId());

    connect(m_composer, &ComposerWidget::voiceRecordToggled, this, [this]() {
        if (m_recorder->isRecording()) {
            // The user's own Stop: what is on screen stays on screen.
            endVoiceRecording(talq::voice::Place{m_activeConvToken,
                                                 m_messages ? m_messages->threadId() : 0});
            return;
        }
        m_recorder->setInputDevice(m_deviceManager->selectedInputDeviceId());
        if (!m_messages || m_messages->conversationToken().isEmpty())
            return;
        // The recording belongs HERE: this room and the topic the composer posts to now. Leaving the
        // room ends it and sends it here; the names are kept for the toast that says so, because a
        // room that is gone by then is no longer in the list.
        m_voiceStart = talq::voice::Place{m_messages->conversationToken(), m_messages->threadId()};
        m_voiceRoomName = m_conversations ? m_conversations->displayNameForToken(m_voiceStart.token)
                                          : QString();
        m_voiceTopicTitle = m_voiceStart.threadId > 0 ? m_activeThreadTitle : QString();
        // Named for Talk's own convention, so other clients label it the way
        // their users expect; the timestamp keeps two recordings apart.
        const QString path = QStandardPaths::writableLocation(QStandardPaths::TempLocation)
            + QStringLiteral("/voice-message-")
            + QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss"))
            + QStringLiteral(".mp3");
        m_video->pause();       // it would be in the message
        m_recorder->start(path);
    });
    connect(m_composer, &ComposerWidget::voiceRecordCancelled, this, [this]() {
        m_recorder->cancel();
    });

    m_selectionBar = new SelectionBarWidget(chatCol);
    m_selectionBar->hide();
    // In the composer's slot, which it takes while the composer is hidden
    // (selectionModeChanged below), at the composer's height then.
    chatLayout->insertWidget(chatLayout->indexOf(m_composer), m_selectionBar);

    // Talking in an archived chat takes it out of the archive: archiving hides a chat from every
    // normal view, and a conversation the user is writing in must not be hidden from them.
    connect(m_messages, &MessageListModel::userSentTo, m_conversations,
            &ConversationListModel::unarchiveIfArchived);
    // Something sent in the background failed where nothing on screen shows it: a forward the
    // outbox gave up on in a room that is not open (its failed bubble with Retry / Discard is in
    // that room), or a reaction. Quiet -- notifySilently, never a sound -- and the in-window toast
    // when the notice is not shown (notifications off, Do Not Disturb).
    connect(m_messages, &MessageListModel::forwardFailedInOtherRoom, this,
            [this](const QString &token) {
        QString name = m_conversations ? m_conversations->displayNameForToken(token) : QString();
        if (name.isEmpty()) name = token;
        quietNotice(tr("Forward failed"), tr("Forward to %1 failed").arg(name));
    });
    connect(m_messages, &MessageListModel::quietFailure, this, [this](const QString &message) {
        quietNotice(tr("Not sent"), message);
    });

    connect(m_composer, &ComposerWidget::sendMessage, this, [this](const QString &text, bool silent) {
        // 0.40.9 — only pass `replyTo` when the user explicitly clicked
        // "Reply" on a specific message. Topic membership goes through
        // m_messages->m_threadId (set by openThread) and the server-side
        // `threadId` parameter, so we no longer overload `replyTo` with
        // the thread root id — that produced a fake "↳ replying to
        // 📌 Refunds" badge on every topic message.
        m_messages->sendMessage(text, m_replyToId, silent);
        m_replyToId = 0;
        m_replyToAuthor.clear();
        m_replyToText.clear();
        m_composer->hideReplyBar();
    });
    // A sticker goes at once and takes the armed reply with it; what is typed in the box stays.
    connect(m_composer, &ComposerWidget::stickerPicked, this, [this](const QString &key) {
        m_topicPullToken.clear();
        talq::stickers::Store::instance().noteUsed(key);
        m_messages->sendSticker(key, m_replyToId);
        m_replyToId = 0;
        m_replyToAuthor.clear();
        m_replyToText.clear();
        m_composer->hideReplyBar();
        m_chatPainter->dismissUnreadSeparator();
    });
    // Where sticker sets come from: the user's own server, or the public repository. No login goes to the second.
    auto *stickerNam = new QNetworkAccessManager(this);
    talq::stickers::Store::instance().setFetch([this, stickerNam](const QString &where, std::function<void(const QByteArray &)> done) {
        QNetworkReply *reply = nullptr;
        if (where.startsWith(QLatin1String("https://"))) {
            QNetworkRequest req{QUrl(where)};
            req.setTransferTimeout(20'000);
            req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
            req.setRawHeader("Accept-Encoding", "identity");
            reply = stickerNam->get(req);
        } else {
            reply = m_api->getAbsoluteUrl(where, 20'000, false);
        }
        // Stopped while it arrives, not after: whoever serves a set must not be able to fill the memory.
        constexpr qint64 kMost = 256 * 1024;   // above the largest picture StickerStore takes
        reply->setReadBufferSize(kMost + 64 * 1024);
        connect(reply, &QNetworkReply::readyRead, reply, [reply]() {
            if (reply->bytesAvailable() > kMost) reply->abort();
        });
        connect(reply, &QNetworkReply::finished, this, [reply, done]() {
            reply->deleteLater();
            const bool ok = reply->error() == QNetworkReply::NoError
                && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200
                && reply->bytesAvailable() <= kMost;
            done(ok ? reply->readAll() : QByteArray());
        });
    });
    const auto stickersOfServer = [this]() {
        if (m_auth->isLoggedIn()) talq::stickers::Store::instance().refreshFromServer();
        else talq::stickers::Store::instance().forgetServerSets();
    };
    connect(m_auth, &AuthManager::loggedInChanged, this, stickersOfServer);
    if (m_auth->isLoggedIn()) QTimer::singleShot(5000, this, stickersOfServer);
    // Staged files, the same way: the reply goes with them (every file of a batch, as the web
    // client does), and the reply bar comes down. Until now the composer sent files itself, so a
    // file sent as a reply lost the reply and left the bar armed for the next message.
    connect(m_composer, &ComposerWidget::sendFilesRequested, this,
            [this](const QStringList &files, const QString &caption, bool firstOwned, bool silent) {
        m_messages->sendFilesWithCaption(files, caption, firstOwned, silent, m_replyToId);
        m_replyToId = 0;
        m_replyToAuthor.clear();
        m_replyToText.clear();
        m_composer->hideReplyBar();
    });
    connect(m_composer, &ComposerWidget::scheduleRequested, this,
            [this](const QString &text, qint64 sendAt, bool silent) {
        // scheduleMessage already wires m_threadId on the body itself,
        // so the same rule applies: replyTo only on explicit replies.
        //
        // The reply is taken off the composer BEFORE the request, for the reason the composer
        // empties its box before it emits: scheduleMessage can refuse at once (a send time that has
        // already passed) and hand the message back through scheduleFailed, whose handler arms
        // the reply again. Clearing after the call undid that. Copied first: hideReplyBar() emits
        // replyBarCancelled, which clears the members too. Nothing about the reply may follow the
        // scheduleMessage call.
        const int replyToId = m_replyToId;
        if (replyToId > 0)
            m_scheduledReplyQuotes.insert(replyToId, ReplyQuote{m_replyToAuthor, m_replyToText});
        m_replyToId = 0;
        m_replyToAuthor.clear();
        m_replyToText.clear();
        m_composer->hideReplyBar();
        m_messages->scheduleMessage(text, sendAt, replyToId, silent);
    });
    connect(m_composer, &ComposerWidget::manageScheduledRequested, this, [this]() {
        if (!m_messages || m_messages->conversationToken().isEmpty()) return;
        if (!m_auth || !m_auth->capabilities().supportsScheduledMessages()) return;
        auto *dlg = new ScheduledMessagesDialog(m_api, m_messages->conversationToken(), this);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        dlg->open();  // non-modal; user can keep typing while reviewing the queue
    });
    connect(m_messages, &MessageListModel::messageScheduled, this,
            [this](qint64 sendAt) {
        // Quick visual confirmation — the scheduled message won't appear in
        // the chat until the server delivers it, so users need something
        // immediate to know the schedule landed. A tooltip near the send
        // button is unobtrusive and self-dismissing.
        const QString when = QDateTime::fromSecsSinceEpoch(sendAt)
                                .toString(QStringLiteral("ddd dd MMM, HH:mm"));
        QToolTip::showText(QCursor::pos(),
                           tr("✓ Scheduled for %1").arg(when),
                           m_composer, QRect(), 3000);
    });
    connect(m_messages, &MessageListModel::scheduleFailed, this,
            [this](const QString &token, const QString &text, const QString &reason,
                   int replyToId, talq::ScheduleRefusal why) {
        // The composer emptied its box when it asked to schedule, so this is the only copy of the
        // text. It goes back to the room it was written for, and never over what is typed now.
        // Restored BEFORE the modal box below opens, so it is already there behind it.
        //
        // A refusal that comes back from the server can come long after the request, and the box
        // may by then hold a file's caption, a reply to another message, or an edit: typed back in,
        // the text would be sent as part of that. Such a box is "taken" (talq::restoreBoxIsTaken)
        // and the text goes to the clipboard, which never touches the box. A refusal made at once
        // (a time already passed) always finds the box free: it is empty, nothing is staged or
        // edited (scheduleAt refuses those) and the reply was taken off before the request went
        // out (the scheduleRequested handler above).
        //
        // A reply goes back as a reply, the way the send outbox keeps one; without the bar, Enter
        // posted it as a plain message (with the bot's @-mention in a bot chat). Never with a blank
        // bar: no quote kept (a logout in between) means no reply.
        const auto quote = m_scheduledReplyQuotes.constFind(replyToId);
        const bool comesBackAsReply = quote != m_scheduledReplyQuotes.constEnd()
            && talq::rearmReplyAfterRefusal(why, /*restoredToComposer*/ true, replyToId,
                                            /*armedReplyToId*/ 0);
        talq::RestoreBox box;
        box.editing = !m_composer || m_composer->isEditing();
        box.stagedFile = m_composer && m_composer->hasStagedAttachment();
        box.hasText = m_composer && !m_composer->currentText().isEmpty();
        box.armedReplyToId = m_replyToId;
        QString where;
        switch (talq::restoreTargetFor(token, m_activeConvToken,
                                       talq::restoreBoxIsTaken(box, replyToId, comesBackAsReply))) {
        case talq::RestoreTarget::Composer: {
            m_composer->setText(talq::mergeRestoredText(m_composer->currentText(), text));
            where = tr("Your message is back in the message box.");
            if (quote != m_scheduledReplyQuotes.constEnd()
                && talq::rearmReplyAfterRefusal(why, /*restoredToComposer*/ true,
                                                replyToId, m_replyToId)) {
                m_replyToId = replyToId;
                m_replyToAuthor = quote->author;
                m_replyToText = quote->bodyHtml;
                showReplyBarFor(m_composer, m_messages, replyToId, quote->author, quote->bodyHtml);
                where = tr("Your message is back in the message box, still as a reply.");
            }
            break;
        }
        case talq::RestoreTarget::RoomDraft:
            m_composerDrafts[token] = talq::mergeRestoredText(m_composerDrafts.value(token), text);
            where = tr("Your message was kept as a draft in that conversation.");
            break;
        case talq::RestoreTarget::Clipboard:
            // The box is taken (an edit, a file's caption, another reply, text a re-armed reply
            // would capture): not lost, and not mixed in. It replaces what the clipboard held.
            QGuiApplication::clipboard()->setText(text);
            where = tr("Your message was copied to the clipboard. What is in the message box was "
                       "left as it is.");
            break;
        }
        QMessageBox::warning(this, tr("Message not scheduled"),
                             reason + QStringLiteral("\n\n") + where);
    });
    connect(m_composer, &ComposerWidget::replyBarCancelled, this, [this]() {
        m_replyToId = 0;
        m_replyToAuthor.clear();
        m_replyToText.clear();
    });
    connect(m_composer, &ComposerWidget::editMessageRequested, this,
            [this](const QString &newText) {
        if (m_editingMessageId <= 0) return;
        m_messages->editMessage(m_editingMessageId, newText);
        m_editingMessageId = 0;
    });
    connect(m_composer, &ComposerWidget::editingBarCancelled, this, [this]() {
        m_editingMessageId = 0;
    });
    // Up-arrow on an empty composer → edit the newest own editable message
    // (common chat-app behaviour). Skip system rows, files (not editable), and unacked
    // optimistic rows. The server enforces the edit time-window; if it's too
    // old the edit PUT fails and editMessage surfaces the error.
    connect(m_composer, &ComposerWidget::editLastRequested, this, [this]() {
        if (!m_messages || !m_auth) return;
        const QString self = m_auth->userId();
        const int rows = m_messages->rowCount();
        for (int i = 0; i < rows; ++i) {   // index 0 = newest
            const QModelIndex idx = m_messages->index(i);
            if (m_messages->data(idx, MessageListModel::ActorIdRole).toString() != self)
                continue;
            if (m_messages->data(idx, MessageListModel::IsSystemRole).toBool())
                continue;
            if (m_messages->data(idx, MessageListModel::HasFileRole).toBool())
                continue;   // edit isn't allowed on file messages
            if (!talq::stickers::keyFromReference(m_messages->data(idx, MessageListModel::ReferenceIdRole).toString()).isEmpty())
                continue;   // a sticker has no text to change
            const int id = m_messages->data(idx, MessageListModel::IdRole).toInt();
            if (id <= 0)
                continue;   // optimistic/not-yet-acked row
            // The stored HTML; same recipe as plainBodyText().
            const QString plain = talq::trimBlankEdges(talq::plainTextFromBodyHtml(talq::geoLinkAsAddress(
                m_messages->data(idx, MessageListModel::MessageTextRole).toString())));
            if (plain.isEmpty())
                continue;
            beginEditingMessage(id, plain);
            break;
        }
    });
    // Dismiss the "New messages" divider the moment the user engages with
    // the composer (click, focus, type, or send).
    connect(m_composer, &ComposerWidget::userInteracted,
            m_chatPainter, &ChatPainter::dismissUnreadSeparator);
    // #182: something sent from the box (typed, then sent before the topic list answered) means the
    // user is writing here; the room must not move away under them. Not userInteracted: that also
    // fires on the box's own focus and text changes when a room opens.
    connect(m_composer, &ComposerWidget::sendMessage, this,
            [this](const QString &, bool) { m_topicPullToken.clear(); });
    connect(m_composer, &ComposerWidget::sendFilesRequested, this, [this]() { m_topicPullToken.clear(); });
    connect(m_composer, &ComposerWidget::voiceRecordToggled, this, [this]() { m_topicPullToken.clear(); });
    connect(m_composer, &ComposerWidget::sendMessage,
            m_chatPainter, [this](const QString &, bool) {
        m_chatPainter->dismissUnreadSeparator();
    });
    // Dismissing the divider visually isn't enough: the server still has
    // the old lastReadMessage, so a chat switch round-trips through
    // setUnreadBoundary and re-shows the divider. Advance the server marker
    // so the next conversation refresh records the chat as fully read.
    connect(m_chatPainter, &ChatPainter::unreadSeparatorDismissed,
            this, [this]() {
        if (m_messages) m_messages->markAsRead();
    });

    connectPollActions();

    // Drag-and-drop files onto chat → show confirmation in composer
    connect(m_chatPainter, &ChatPainter::filesDropped, m_composer, &ComposerWidget::showPendingFiles);

    // Infinite scroll: load older history when user scrolls near top.
    connect(m_chatPainter, &ChatPainter::moreHistoryRequested, m_messages, &MessageListModel::loadHistory);

    // Selection mode
    connect(m_chatPainter, &ChatPainter::selectionModeChanged, this, [this](bool active) {
        if (active) {
            // The bar takes the composer's full height, so the chat above it does
            // not move and the bar is never a thin strip.
            const int composerH = m_composer->isVisible() ? m_composer->height()
                                                          : m_composer->sizeHint().height();
            m_selectionBar->setMinimumHeight(qMax(composerH, m_selectionBar->sizeHint().height()));
            m_composer->hide();
            m_selectionBar->show();
            m_chatPainter->setFocus();
        } else {
            m_selectionBar->hide();
            if (m_chatMode)
                m_composer->show();
        }
    });
    connect(m_chatPainter, &ChatPainter::selectionContextMenuRequested, this,
            [this](const QPoint &globalPos) {
        const int count = m_chatPainter->selectedMessages().size();
        if (!count) return;
        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        menu->addAction(tr("Forward %n message(s)", nullptr, count), m_selectionBar,
                        &SelectionBarWidget::forwardClicked);
        menu->addAction(tr("Copy"), m_selectionBar, &SelectionBarWidget::copyClicked);
        if (m_chatPainter->allSelectedOwn())
            menu->addAction(tr("Delete"), m_selectionBar, &SelectionBarWidget::deleteClicked);
        menu->addSeparator();
        menu->addAction(tr("Cancel selection"), m_selectionBar, &SelectionBarWidget::cancelClicked);
        menu->popup(globalPos);
    });

    // "Transcribe again" under a voice message: which language first.
    connect(m_chatPainter, &ChatPainter::transcribeAgainRequested, this,
            [this](int msgId, int fileId, const QPoint &globalPos) {
        if (!m_messages) return;
        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        addTranscriptLanguageActions(menu, m_messages->conversationToken(), msgId, fileId, true);
        menu->popup(globalPos);
    });

    connect(m_chatPainter, &ChatPainter::selectionChanged, this, [this](int count) {
        m_selectionBar->setCount(count);
        m_selectionBar->setDeleteVisible(m_chatPainter->allSelectedOwn());
    });

    connect(m_selectionBar, &SelectionBarWidget::cancelClicked, this, [this]() {
        m_chatPainter->exitSelectionMode();
    });

    connect(m_selectionBar, &SelectionBarWidget::copyClicked, this, [this]() {
        auto messages = m_chatPainter->selectedMessages();
        QString text;
        for (const auto &msg : messages) {
            QString body = plainBodyText(msg);
            // The header carries the DATE as well as the time: the bubble's own
            // "HH:mm" says nothing once it is pasted away from its separator.
            text += talq::copiedMessageHeader(
                        msg.value("actorName").toString(),
                        msg.value("timestamp").toLongLong(),
                        msg.value("timeString").toString())
                + QLatin1Char('\n') + body + QStringLiteral("\n\n");
        }
        if (!text.isEmpty())
            QApplication::clipboard()->setText(text.trimmed());
        m_chatPainter->exitSelectionMode();
    });

    connect(m_selectionBar, &SelectionBarWidget::deleteClicked, this, [this]() {
        auto messages = m_chatPainter->selectedMessages();
        int count = messages.size();
        const QString title = count == 1
            ? tr("Delete 1 message")
            : tr("Delete %n messages", "", count);
        const QString body = count == 1
            ? tr("Are you sure you want to delete 1 message?")
            : tr("Are you sure you want to delete %n messages?", "", count);
        auto reply = QMessageBox::question(this, title, body,
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (reply == QMessageBox::Yes) {
            for (const auto &msg : messages)
                m_messages->deleteMessage(msg.value("messageId").toInt());
            m_chatPainter->exitSelectionMode();
        }
    });

    // Clicking the quote on a reply drives back to the message it quotes.
    connect(m_chatPainter, &ChatPainter::quotedMessageClicked,
            this, &MainWindow::jumpToMessage);

    connect(m_chatPainter, &ChatPainter::avatarClicked,
            this, &MainWindow::showPersonCard);

    connect(m_selectionBar, &SelectionBarWidget::forwardClicked, this, [this]() {
        auto messages = m_chatPainter->selectedMessages();
        if (messages.isEmpty()) return;

        auto *picker = new ConversationPickerDialog(m_conversations, m_activeConvToken, this);
        if (picker->exec() == QDialog::Accepted) {
            QString targetToken = picker->selectedToken();
            for (const auto &msg : messages)
                forwardOneMessage(msg, targetToken);
            m_chatPainter->exitSelectionMode();
        }
        picker->deleteLater();
    });

    auto *copyShortcut = new QShortcut(QKeySequence::Copy, m_chatPainter);
    connect(copyShortcut, &QShortcut::activated, this, [this]() {
        if (m_chatPainter->selectionMode())
            emit m_selectionBar->copyClicked();
    });

    m_imageClipboard = new ImageClipboard(m_api, m_messages, this);

    // A task-list box in an own message was clicked: tick or untick it by
    // editing the message, through the ordinary edit (TaskListLogic.h). The
    // painter offers the click only where the server would take the edit; the
    // text to send is worked out from the server's copy and refused unless it
    // changes exactly that one box.
    connect(m_chatPainter, &ChatPainter::taskBoxToggled, this,
            [this](int msgId, int box, bool wasChecked) {
        if (!m_messages || !m_auth || msgId <= 0) return;
        if (m_editingMessageId == msgId) {
            // The edit bar holds the text from before the tick, and saving it
            // would put the box back.
            showToast(tr("Finish editing this message first"));
            return;
        }
        constexpr qint64 kTaskTickStaleMs = 30000;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const auto inFlight = m_taskTickInFlight.constFind(msgId);
        if (inFlight != m_taskTickInFlight.constEnd() && now - inFlight.value() < kTaskTickStaleMs) {
            showToast(tr("Still saving the last change to this list"));
            return;
        }
        const QString body = m_messages->taskToggledBodyFor(msgId, box, wasChecked,
                                                            m_auth->userId());
        if (body.isEmpty()) {
            qWarning() << "task box: no exact edit for message" << msgId << "box" << box;
            showToast(tr("Couldn't change this box. Edit the message instead."));
            return;
        }
        m_taskTickInFlight.insert(msgId, now);
        m_messages->editMessage(msgId, body);
    });
    connect(m_messages, &MessageListModel::editFinished, this, [this](int msgId, bool) {
        m_taskTickInFlight.remove(msgId);
    });

    // The warning on an unsent message was clicked: Retry now / Discard. Retry
    // goes through the outbox's check-then-resend, so it cannot post a second
    // copy of a message that actually landed. (Before this nothing in the UI
    // could reach retryMessage at all -- its only caller was the QML bubble,
    // gone since the painter became the only chat renderer.)
    connect(m_chatPainter, &ChatPainter::retryRequested, this,
            [this](int tempId, const QPoint &globalPos) {
        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        // While the last attempt is still in flight its answer is on its way and
        // there is nothing to retry yet; saying so beats a click that does nothing.
        const bool canRetry = m_messages->canRetry(tempId);
        QAction *retry   = menu->addAction(canRetry ? tr("Retry now") : tr("Still trying…"));
        retry->setEnabled(canRetry);
        QAction *discard = menu->addAction(tr("Discard message"));
        connect(retry, &QAction::triggered, this,
                [this, tempId]() { m_messages->retryMessage(tempId); });
        connect(discard, &QAction::triggered, this,
                [this, tempId]() { m_messages->discardFailed(tempId); });
        menu->popup(globalPos);
    });

    // Right-click context menu on messages
    connect(m_chatPainter, &ChatPainter::contextMenuRequested, this, [this](const QVariantMap &msg, const QPoint &globalPos) {
        int msgId = msg.value("messageId").toInt();
        bool isOwn = msg.value("isOwn").toBool();
        QString text = msg.value("messageText").toString();
        QString author = msg.value("actorName").toString();
        int fileId = msg.value("fileId").toInt();
        QString fileName = msg.value("fileName").toString();
        bool hasFile = msg.value("hasFile").toBool();
        QString fileMime = msg.value("fileMime").toString();

        PainterTheme th(m_themeId, m_fontScale);
        auto hx = [](const QColor &c){ return c.name(QColor::HexRgb); };

        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        // Was a bespoke stylesheet (bgSecondary ground, its own padding/item
        // metrics) that made this menu render differently from every other
        // QMenu in the app. Freshly constructed per right-click (never
        // cached), so it picks up the current app-wide AppStyle sheet
        // (qApp->setStyleSheet, regenerated on every theme switch) with no
        // per-instance override needed -- same ground, item padding, and
        // hover/selected colours as the sidebar filter menu and every other
        // menu now.

        // Emoji quick-react row
        auto *emojiRow = new QWidgetAction(menu);
        auto *emojiWidget = new QWidget(menu);
        emojiWidget->setStyleSheet(QStringLiteral("background: %1; border-radius: 8px; margin: 2px;")
            .arg(hx(th.bgSurface)));
        auto *emojiLayout = new QHBoxLayout(emojiWidget);
        emojiLayout->setContentsMargins(6, 4, 6, 4);
        emojiLayout->setSpacing(2);
        QStringList emojis = {"\U0001F44D", "\u2764\uFE0F", "\U0001F602", "\U0001F62E", "\U0001F622", "\U0001F389"};
        for (const auto &emoji : emojis) {
            auto *btn = new QPushButton(emoji, emojiWidget);
            btn->setFixedSize(34, 34);
            btn->setFlat(true);
            btn->setCursor(Qt::PointingHandCursor);
            btn->setStyleSheet(QStringLiteral(
                "QPushButton { font-size: 18px; border: none; border-radius: 8px; background: transparent; }"
                "QPushButton:hover { background: %1; }"
            ).arg(hx(th.bgHover)));
            connect(btn, &QPushButton::clicked, this, [this, msgId, emoji, menu]() {
                m_messages->addReaction(msgId, emoji);
                menu->close();
            });
            emojiLayout->addWidget(btn);
        }
        emojiRow->setDefaultWidget(emojiWidget);
        menu->addAction(emojiRow);
        menu->addSeparator();

        // File actions
        if (hasFile) {
            // The sharer set hide-download on this share. The server still
            // serves the bytes -- "Open in Nextcloud" below reaches them, and
            // so does any browser -- so this is not a boundary being enforced,
            // it is a stated intent being honoured. Not offering the action is
            // the whole of what a client can honestly do about it.
            if (!msg.value("fileHideDownload").toBool()) {
                menu->addAction(tr("\u2B07\uFE0F  Download"), this, [this, fileId, fileName]() {
                    // Menu Download SAVES; it does not open. The click on the
                    // bubble is the gesture that means "show me this".
                    m_messages->downloadFile(fileId, fileName, /*openWhenDone*/ false);
                });
            }
            // Straight from the chat, without opening the viewer first. Same
            // hide-download rule as Download above; see ImageCopyLogic.h.
            if (talq::offerCopyImage(fileMime.toStdString(), fileId,
                                     msg.value("fileHideDownload").toBool())) {
                menu->addAction(QStringLiteral("\U0001F5BC\uFE0F  ") + tr("Copy image"), this,
                                [this, fileId, fileMime]() {
                    showToast(tr("Copying image\u2026"));
                    m_imageClipboard->copy(fileId, fileMime, [this](bool ok) {
                        showToast(ok ? tr("Image copied") : tr("Couldn't copy the image"));
                    });
                });
            }
            menu->addAction(tr("\u2601\uFE0F  Open in Nextcloud"), this, [this, fileId]() {
                QDesktopServices::openUrl(QUrl(m_api->serverUrl() + "/f/" + QString::number(fileId)));
            });
        }

        // Transcribe (voice messages only, when the server offers speech-to-text;
        // ChatPainter decided that). The painted control under the card does the
        // same; this is the route a keyboard or a screen-reader user has.
        if (msg.value("transcriptEligible").toBool()) {
            auto *service = m_chatPainter->transcripts();
            const QString token = m_messages->conversationToken();
            const QString id = talq::transcript::customId(token, msgId);
            const auto view = service->lookup(id);
            const bool again = view.state == VoiceTranscriptService::State::Done
                || (view.state == VoiceTranscriptService::State::Failed && view.hasResult);
            if (view.state == VoiceTranscriptService::State::Working) {
                menu->addAction(tr("Cancel transcription"), service, [service, id]() {
                    service->cancel(id);
                });
            } else {
                menu->addAction(again ? tr("Transcribe again")
                    : view.state == VoiceTranscriptService::State::Failed ? tr("Retry")
                    : tr("Transcribe voice message"),
                    service, [service, token, msgId, fileId, again]() {
                        service->start(token, msgId, fileId, again);
                    });
                if (!service->availableLanguages().isEmpty())
                    addTranscriptLanguageActions(menu->addMenu(tr("Transcription language")),
                                                 token, msgId, fileId, again);
            }
            if (view.state == VoiceTranscriptService::State::Done) {
                const bool collapsed = view.collapsed;
                menu->addAction(collapsed ? tr("Show transcript") : tr("Hide transcript"),
                    service, [service, id, collapsed]() { service->setCollapsed(id, !collapsed); });
            }
            if (!view.text.isEmpty()) {
                const QString transcript = view.text;
                menu->addAction(tr("Copy transcript"), this, [this, transcript]() {
                    QGuiApplication::clipboard()->setText(transcript);
                    showToast(tr("Transcript copied"));
                });
            }
            menu->addSeparator();
        }

        // Standard actions
        // NOT plainBodyText(): that adds a "[File: name]" placeholder and trims,
        // and this entry has always put exactly the body text on the clipboard
        // (an image message's is empty). Only the html -> text step changed:
        // `text` is escaped HTML, so a tag-stripping regex left "a &lt; b" for
        // a message that said "a < b".
        menu->addAction(QStringLiteral("\U0001F4CB  ") + tr("Copy"), this, [text]() {
            QApplication::clipboard()->setText(talq::plainTextFromBodyHtml(talq::geoLinkAsAddress(text)));
        });
        menu->addAction(tr("\u21A9\uFE0F  Reply"), this, [this, msgId, author, text]() {
            m_replyToId = msgId;
            m_replyToAuthor = author;
            m_replyToText = text;
            // Show the reply preview bar above the composer \u2014 same as the
            // hover-icon path. Without this the reply was armed but invisible,
            // so it looked like nothing happened (field report 2026-06-04).
            showReplyBarFor(m_composer, m_messages, msgId, author, text);
            m_composer->setFocus();
        });
        menu->addAction(tr("\u2197\uFE0F  Forward"), this, [this, msg]() {
            auto *picker = new ConversationPickerDialog(m_conversations, m_activeConvToken, this);
            if (picker->exec() == QDialog::Accepted)
                forwardOneMessage(msg, picker->selectedToken());
            picker->deleteLater();
        });
        // Pin. Offered ONLY where it can actually work.
        //
        // The route is #[RequireModeratorParticipant] (ChatController.php:2157),
        // but until 0.65.3 the entry was shown to everyone — so an ordinary
        // participant clicking Pin got a 403 that the model reported as a bare
        // "Failed to pin message", with nothing to suggest the action was never
        // theirs to take. It was also ungated on the capability, so on a server
        // without `pinned-messages` it 404'd just as quietly.
        //
        // Not offering an action beats offering one that silently fails. There
        // is deliberately no matching Unpin here: Talk does not put a pinned
        // flag on the message (there is no `isPinned` in ResponseDefinitions),
        // so a client cannot tell whether THIS message is the pinned one
        // without fetching the room's pinned bucket — and an Unpin that might
        // be a no-op is exactly the kind of misleading control being removed.
        {
            const int myType = m_conversations
                                   ? m_conversations->participantTypeForToken(m_activeConvToken)
                                   : int(RoomParticipant::User);
            const bool isModerator = myType == RoomParticipant::Owner
                                     || myType == RoomParticipant::Moderator
                                     || myType == RoomParticipant::GuestModerator;
            if (isModerator && m_auth && m_auth->capabilities().supportsPinnedMessages()) {
                menu->addAction(QStringLiteral("\U0001F4CC  ") + tr("Pin"), this, [this, msgId]() {
                    m_messages->pinMessage(msgId);
                });
            }
        }
        menu->addAction(QStringLiteral("\U0001F517  ") + tr("Copy link"), this, [this, msgId]() {
            QString link = m_messages->messageLink(msgId);
            QApplication::clipboard()->setText(link);
        });
        // "Mark as unread" only makes sense for incoming messages — your own
        // messages are read by definition the moment you send them, and the
        // server's lastReadMessage tracks the current user only.
        if (!isOwn) {
            menu->addAction(QStringLiteral("\U0001F4E9  ") + tr("Mark as unread"), this, [this, msgId]() {
                m_messages->markAsUnread(msgId);
            });
        }
        // Threads are available in every real conversation type — 1:1,
        // group, public. Earlier `>= 2` gate was too conservative: the
        // upstream Talk web client offers threads in 1:1 chats, and our
        // createNewTopic flow is just "send a seed message + name it",
        // which is type-agnostic. Server-side capability gates the rest.
        if (m_header->conversationType() >= 1) {
            menu->addAction(QStringLiteral("\U0001F4AC  ") + tr("Thread"), this, [this, msgId]() {
                openThread(msgId, tr("Thread"));
            });
        }

        auto *remindSubmenu = menu->addMenu(tr("\u23F0  Remind me\u2026"));
        remindSubmenu->setStyleSheet(menu->styleSheet());
        struct QuickPick { const char *label; int hours; };
        const auto addQuick = [this, msgId, remindSubmenu](const QString &label,
                                                            const QDateTime &when) {
            remindSubmenu->addAction(label, this, [this, msgId, when]() {
                scheduleReminder(msgId, when);
            });
        };
        QDateTime now = QDateTime::currentDateTime();
        addQuick(tr("In 20 minutes"), now.addSecs(20 * 60));
        addQuick(tr("In 1 hour"),      now.addSecs(60 * 60));
        addQuick(tr("In 3 hours"),     now.addSecs(3 * 60 * 60));
        QDateTime tomorrow = now.addDays(1);
        tomorrow.setTime(QTime(8, 0));
        addQuick(tr("Tomorrow 8:00"), tomorrow);
        QDateTime nextWeek = now.addDays(7 - now.date().dayOfWeek() + 1);   // next Monday
        nextWeek.setTime(QTime(9, 0));
        addQuick(tr("Next Monday 9:00"), nextWeek);
        remindSubmenu->addSeparator();
        remindSubmenu->addAction(tr("Custom time\u2026"), this, [this, msgId]() {
            QDateTime when = askReminderTime();
            if (when.isValid()) scheduleReminder(msgId, when);
        });

        if (isOwn) {
            menu->addSeparator();
            if (!hasFile && msg.value("sticker").toString().isEmpty()) {
                menu->addAction(tr("\u270F\uFE0F  Edit"), this, [this, msgId, msg]() {
                    beginEditingMessage(msgId, plainBodyText(msg));
                });
            }
            menu->addAction(QStringLiteral("\U0001F5D1\uFE0F  ") + tr("Delete"), this, [this, msgId]() {
                auto reply = QMessageBox::question(this, tr("Delete message"),
                    tr("Are you sure you want to delete this message?"),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
                if (reply == QMessageBox::Yes)
                    m_messages->deleteMessage(msgId);
            });
        }

        menu->addSeparator();
        menu->addAction(tr("\u2610  Select"), this, [this, msgId]() {
            m_chatPainter->enterSelectionMode(msgId);
        });
        if (!isOwn) {
            menu->addAction(QStringLiteral("\U0001F6A9  ") + tr("Report\u2026"), this,
                            [this, msgId, author, text, fileName, msg]() {
                talq::ReportedMessage r;
                r.author = author;
                r.text = talq::plainTextFromBodyHtml(talq::geoLinkAsAddress(text)).trimmed();
                r.fileName = fileName;
                r.link = m_messages->messageLink(msgId);
                if (const qint64 secs = msg.value(QStringLiteral("timestamp")).toLongLong(); secs > 0)
                    r.when = QDateTime::fromSecsSinceEpoch(secs);
                auto *dlg = new ReportDialog(r, PainterTheme(m_themeId, m_fontScale), this);
                dlg->setAttribute(Qt::WA_DeleteOnClose);
                dlg->open();
            });
        }

        menu->popup(globalPos);
    });

    // Reply from hover button
    connect(m_chatPainter, &ChatPainter::replyRequested, this, [this](int msgId, const QString &author, const QString &text) {
        m_replyToId = msgId;
        m_replyToAuthor = author;
        m_replyToText = text;
        // Show reply bar in composer
        showReplyBarFor(m_composer, m_messages, msgId, author, text);
        m_composer->setFocus();
    });

    // React from hover button — show quick emoji menu next to button
    connect(m_chatPainter, &ChatPainter::reactRequested, this, [this](int msgId, const QPoint &globalPos) {
        PainterTheme th(m_themeId, m_fontScale);
        auto hx = [](const QColor &c){ return c.name(QColor::HexRgb); };

        auto *menu = new QMenu(this);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        // DELIBERATE departure from the canonical QMenu rule in
        // AppStyle.cpp:299-307 — flagged by the 0.62.3 design audit as "two
        // QMenu looks", and kept on purpose rather than converged.
        //
        // This is not a menu of rows; it is a single horizontal strip of emoji
        // buttons. The 20px radius makes it read as a PILL floating over the
        // message (the shape the quick-react affordance wants), where the
        // canonical 10px reads as a dropdown that lost its items. bgSecondary
        // rather than bgSurface sets it back from the chat ground it hovers
        // over, and 4px padding keeps the strip tight to the buttons.
        //
        // Every value still comes from PainterTheme, so it tracks the theme
        // like everything else; only the geometry is local. Do not "fix" this
        // to match the rule without also rethinking the shape.
        menu->setStyleSheet(QStringLiteral(
            "QMenu { background: %1; border: 1px solid %2; border-radius: 20px; padding: 4px; }"
        ).arg(hx(th.bgSecondary), hx(th.divider)));
        auto *emojiRow = new QWidgetAction(menu);
        auto *w = new QWidget(menu);
        auto *layout = new QHBoxLayout(w);
        layout->setContentsMargins(4, 2, 4, 2);
        layout->setSpacing(2);
        QStringList emojis = {"\U0001F44D", "\u2764\uFE0F", "\U0001F602", "\U0001F62E", "\U0001F622", "\U0001F389"};
        for (const auto &emoji : emojis) {
            auto *btn = new QPushButton(emoji, w);
            btn->setFixedSize(34, 34);
            btn->setFlat(true);
            btn->setCursor(Qt::PointingHandCursor);
            btn->setStyleSheet(QStringLiteral(
                "QPushButton { font-size: 18px; border: none; border-radius: 8px; }"
                "QPushButton:hover { background: %1; }"
            ).arg(hx(th.bgHover)));
            connect(btn, &QPushButton::clicked, this, [this, msgId, emoji, menu]() {
                m_messages->addReaction(msgId, emoji);
                menu->close();
            });
            layout->addWidget(btn);
        }
        emojiRow->setDefaultWidget(w);
        menu->addAction(emojiRow);
        // Position next to the button, not under it
        menu->popup(QPoint(globalPos.x() + 16, globalPos.y() - 20));
    });

    // Chat mouse interaction — wheel and click are handled by ChatPainter directly
    // Link/file clicks from ChatPainter signals
    connect(m_chatPainter, &ChatPainter::linkActivated, this, [](const QString &url) {
        // ChatPainter has already judged it; the text is a stranger's, so the
        // one place that hands anything to the operating system asks again.
        if (talq::markdown::isOpenableLinkUrl(url))
            QDesktopServices::openUrl(QUrl(url));
    });
    // A poll card opens the voting dialog. The card itself is deliberately
    // non-interactive -- see ChatPainter::paintPollCard for why.
    connect(m_chatPainter, &ChatPainter::pollClicked, this, [this](int pollId) {
        if (!m_messages || m_messages->conversationToken().isEmpty()) return;
        const QString token = m_messages->conversationToken();
        const int myType = m_conversations->participantTypeForToken(token);
        auto *dlg = new PollDialog(m_api, token, pollId,
                                   myType == RoomParticipant::Owner
                                       || myType == RoomParticipant::Moderator
                                       || myType == RoomParticipant::GuestModerator,
                                   this);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        connect(dlg, &QDialog::finished, m_chatPainter, [this, token, pollId]() {
            m_chatPainter->polls()->touch(token, pollId);
        });
        dlg->show();
    });

    // Inline audio. A click on the round control plays or pauses; a click on
    // the track seeks. Both arrive through one signal because the bubble is
    // painted rather than built from widgets, so the hit test is the only
    // thing that knows which part of the row was pressed.
    connect(m_chatPainter, &ChatPainter::audioClicked, this,
            [this](int fileId, const QString &fileName, double frac, bool onTrack) {
        m_video->pause();
        playAudioAttachment(fileId, fileName, frac, onTrack);
    });
    // The speed chip: one speed for every clip, kept by the player.
    connect(m_chatPainter, &ChatPainter::audioSpeedClicked, this, [this]() {
        if (m_audio)
            m_audio->setRate(AudioPlayer::nextRate(m_audio->rate()));
    });

    connect(m_chatPainter, &ChatPainter::stickerClicked, this, [this](const QString &key) { StickerZoom::open(this, key); });
    connect(m_chatPainter, &ChatPainter::fileClicked, this,
            [this](int fileId, const QString &mime, const QString &fileName, int messageId) {
        if (mime.startsWith("image/")) {
            QImage placeholder = m_chatPainter->cachedPreview(fileId);
            ImageViewerDialog *viewer = ensureImageViewer();
            // A photo of an album (core/AlbumLogic.h): the viewer steps through the
            // album's pictures, each with the chat's thumbnail while it loads. The
            // album of the MESSAGE clicked, opened on its picture: the same file
            // can be in the chat twice.
            int start = -1;
            const QVector<talq::album::MediaItem> album =
                m_chatPainter->albumPicturesFor(messageId, &start);
            if (album.size() > 1 && start >= 0) {
                const QPointer<ChatPainter> painter(m_chatPainter);
                viewer->setAlbum(album, start, [painter](int id) {
                    return painter ? painter->cachedPreview(id) : QImage();
                });
            } else {
                viewer->setImage(fileId, fileName, mime, placeholder);
            }
            viewer->show();
            viewer->raise();
            viewer->activateWindow();
        } else if (mime.startsWith(QLatin1String("video/"))) {
            playVideo(fileId, fileName, messageId);
        } else {
            m_messages->downloadFile(fileId, fileName);
        }
    });
    connect(m_chatPainter, &ChatPainter::reactionClicked, this, [this](int msgId, const QString &emoji) {
        m_messages->addReaction(msgId, emoji);
    });

    // Splitter: sidebar | topics | chat
    m_splitter = new QSplitter(Qt::Horizontal, m_chatPage);
    m_splitter->addWidget(m_sidebarHost);
    m_splitter->addWidget(m_topicColumn);
    m_splitter->addWidget(chatCol);
    m_splitter->setStretchFactor(0, 0);
    m_splitter->setStretchFactor(1, 0);
    m_splitter->setStretchFactor(2, 1);
    m_splitter->setSizes({280, 0, 700});
    m_splitter->setHandleWidth(1);

    // Restore the previous session's sidebar / chat-pane widths if the user
    // ever dragged the handle. The setSizes() above is the seed; if the
    // QSettings blob is present and not empty, restoreState() overwrites
    // it. On first run (no blob) we keep the defaults. Use
    // splitterMoved for live save instead of waiting for close — a crash
    // or kill loses the new width otherwise.
    {
        const QByteArray saved =
            m_settings.value("WindowGeometry/splitterState").toByteArray();
        if (!saved.isEmpty()) {
            m_splitter->resize(4000, 100);   // not laid out yet: too small, it would cut what it restores
            m_splitter->restoreState(saved);
        }
    }
    // The chat list's own width, kept apart from the splitter's state: that one is as wide as the window
    // of the moment and counts the topics column in. Taken over from that state once, the first time. A
    // list that had been dragged to nothing there (it was gone until somebody found the edge again)
    // becomes icons.
    if (!m_settings.contains(QStringLiteral("Sidebar/width"))) {
        const bool saved = m_settings.contains(QStringLiteral("WindowGeometry/splitterState"));
        const int width = saved ? m_splitter->sizes().value(0) : 280;
        if (width == 0 && !m_settings.contains(talq::topicview::listModeKey()))
            m_settings.setValue(talq::topicview::listModeKey(), talq::topicview::id(talq::topicview::ListMode::Icons));
        m_settings.setValue(QStringLiteral("Sidebar/width"), width >= talq::topicview::kListMin ? width : 280);
    }
    m_splitter->setCollapsible(1, false);
    m_splitter->setCollapsible(2, false);
    if (talq::topicview::listMode(m_settings) == talq::topicview::ListMode::Icons)
        showSidebarSqueezed(true);
    else
        arrangeHeader();
    // Again once the window has its size: until then the splitter is too small to give it.
    QTimer::singleShot(0, this, &MainWindow::applyTopicView);
    connect(m_splitter, &QSplitter::splitterMoved, this,
            [this](int, int) {
        const QList<int> now = m_splitter->sizes();
        if (!m_sidebarSqueezed && now.value(0) == 0) {
            QTimer::singleShot(0, this, [this]() { setSidebarSqueezed(true); });
            return;
        }
        // splitterMoved fires per pixel during drag — collapse to one
        // QSettings write after the user releases by deferring through a
        // 250 ms single-shot timer. Same debounce shape as the
        // background-settings live-apply path.
        if (!m_splitterSaveDebounce) {
            m_splitterSaveDebounce = new QTimer(this);
            m_splitterSaveDebounce->setSingleShot(true);
            m_splitterSaveDebounce->setInterval(250);
            connect(m_splitterSaveDebounce, &QTimer::timeout, this, [this]() {
                if (!m_splitter) return;
                // Still held: a pause on the way to the edge is no width that was chosen.
                if (QGuiApplication::mouseButtons() & Qt::LeftButton) {
                    m_splitterSaveDebounce->start();
                    return;
                }
                const QList<int> sizes = m_splitter->sizes();
                if (sizes.value(0) > 0)   // dragged away: that is the icons, not a width
                    m_settings.setValue("WindowGeometry/splitterState", m_splitter->saveState());
                if (m_topicColumn->isVisible())
                    m_settings.setValue(QStringLiteral("Topics/columnWidth"), sizes.value(1));
                if (!m_sidebarSqueezed && sizes.value(0) > 0)
                    m_settings.setValue(QStringLiteral("Sidebar/width"), sizes.value(0));
                applyTopicView();   // does the column still fit?
            });
        }
        m_splitterSaveDebounce->start();
    });

    mainLayout->addWidget(m_splitter);
    m_folderStrip->raise();
    m_sidebarCol->raise();
    m_listGrip = new talq::EdgeGrip(m_splitter, m_chatPage);
    m_listGrip->raise();
    m_searchField->installEventFilter(this);   // m_listSearch
    showListLooks(m_sidebarSqueezed);
    placeSidebar();

    // Initial chrome styling from the active theme (re-applied on theme change
    // by applyThemeId → restyleChrome).
    restyleChrome();

    // ── Model signals ──
    connect(m_messages, &MessageListModel::conversationTokenChanged, this, [this]() {
        closeThread();
        // bug 1 — pin to bottom across the whole open sequence (cache load,
        // refreshLatest reset, and the ~1s-later poll delivery), so a message
        // that lands just after open isn't left below the fold by the
        // open-time reset churn. Cleared automatically on user scroll-up.
        m_chatPainter->pinToBottom();
    });

    // 0.52.7 — coalesced per-topic-unread refresh (see m_topicUnreadDebounce).
    m_topicUnreadDebounce.setSingleShot(true);
    m_topicUnreadDebounce.setInterval(400);
    connect(&m_topicUnreadDebounce, &QTimer::timeout, this, [this]() {
        if (m_threads && m_showTopics)
            m_threads->refresh();
    });
    connect(m_messages, &MessageListModel::newMessagesAtEnd, this, [this]() {
        if (m_chatPainter->atBottom())
            m_chatPainter->scrollToBottom();
        // 0.52.7 — a live message just landed in the open conversation; recompute
        // the per-topic unread so the topic bar's counter updates (it previously
        // only refreshed on conversation-open / window activation, so a reply in
        // another topic while you watched showed no count). Debounced + gated on
        // m_showTopics so a 1:1 room never fetches and rapid batches / your own
        // sends collapse into one trailing fetch (the currently-open topic is also
        // pinned to 0 in fetchThreads, so this can't flicker the topic you're in).
        if (m_showTopics)
            m_topicUnreadDebounce.start();
    });
    // A topic was made: the strip asks the server again, also while General (which
    // does not show the topic's rows) is the open view.
    connect(m_messages, &MessageListModel::topicsCreated, this, [this]() {
        if (m_showTopics)
            m_topicUnreadDebounce.start();
    });
    connect(m_messages, &MessageListModel::errorOccurred, this, [this](const QString &error) {
        QMessageBox::warning(this, "Error", error);
    });
    connect(m_messages, &MessageListModel::messageSent, this, [this]() {
        m_chatPainter->scrollToBottom();
    });

    connect(m_messages, &MessageListModel::loadingChanged, this, [this]() {
        m_header->setLoading(m_messages->isLoading());
    });

    // Update header peer status when user statuses refresh
    connect(m_conversations, &QAbstractItemModel::dataChanged, this, [this](const QModelIndex &, const QModelIndex &, const QList<int> &roles) {
        if (!roles.contains(ConversationListModel::UserStatusRole) || m_activeConvToken.isEmpty())
            return;
        // Find the active conversation and update the header
        int count = m_conversations->rowCount();
        for (int i = 0; i < count; ++i) {
            QModelIndex idx = m_conversations->index(i, 0);
            if (idx.data(ConversationListModel::TokenRole).toString() == m_activeConvToken) {
                QString status  = idx.data(ConversationListModel::UserStatusRole).toString();
                QString message = idx.data(ConversationListModel::UserStatusMessageRole).toString();
                QString icon    = idx.data(ConversationListModel::UserStatusIconRole).toString();
                m_header->setPeerStatus(status, message, icon);
                break;
            }
        }
    });

    // Topics panel visibility: show in any real conversation (1:1,
    // group, public) the server allows threads in, regardless of
    // whether topics exist yet — otherwise users can't discover the
    // "+ New topic" button to create the first one.
    connect(m_threads, &ThreadListModel::hasTopicsChanged, this, [this]() {
        const bool isRealConv = m_header->conversationType() >= 1;
        const bool active     = isRealConv && m_auth->hasThreadsSupport();
        updateTopicMode(active);
    });
    // #182: the first scan of a room opened from the chat list decides where it opens.
    connect(m_threads, &ThreadListModel::topicsScanned, this, &MainWindow::maybeOpenUnreadTopic);
    connect(m_threads, &ThreadListModel::loadingChanged, this, &MainWindow::applyTopicView);
    connect(m_threads, &ThreadListModel::loadingChanged, this, &MainWindow::updateWatchedRoom);
    connect(m_threads, &ThreadListModel::hasTopicsChanged, this, &MainWindow::updateWatchedRoom);
    connect(m_threads, &QAbstractItemModel::modelReset, this, &MainWindow::pushTopicsToList);
    connect(m_threads, &QAbstractItemModel::dataChanged, this, &MainWindow::pushTopicsToList);
    connect(m_threads, &QAbstractItemModel::rowsInserted, this, &MainWindow::pushTopicsToList);
    connect(m_threads, &QAbstractItemModel::rowsRemoved, this, &MainWindow::pushTopicsToList);
    connect(m_sidebar, &SidebarPainter::topicClicked, this, &MainWindow::topicPicked);
    connect(m_sidebar, &SidebarPainter::newTopicRequested, this, &MainWindow::createNewTopic);
    connect(m_sidebar, &SidebarPainter::topicMenuRequested, this, [this](int id, QString title, qreal x, qreal y) {
        if (id == 0) {
            // The main chat's row: where this chat's topics are, the way back from the list.
            QMenu menu(this);
            QAction *column = menu.addAction(tr("Show the topics beside the chat list"));
            QAction *tabs = menu.addAction(tr("Show the topics as tabs above the messages"));
            QAction *picked = menu.exec(QPoint(int(x), int(y)));
            if (picked == column || picked == tabs) setTopicColumnWanted(picked == column);
            return;
        }
        talq::showTopicMenu(this, m_threads, id, title, m_auth->hasThreadsSupport(), QPoint(int(x), int(y)),
                            [this]() { showFollowedTopics(); });
    });

    // Keep header updated with typing/call state
    connect(m_signaling, &SignalingClient::typingUserChanged, this, [this]() {
        m_header->setTypingUser(m_signaling->typingUser());
        bool typing = !m_signaling->typingUser().isEmpty()
                    && m_signaling->typingRoom() == m_messages->conversationToken();
        m_header->setIsTyping(typing);
    });

    connect(m_callManager, &CallManager::stateChanged, this, [this]() {
        const CallManager::CallState st = m_callManager->state();
        m_userStatus->setCallActive(st != CallManager::Idle);
        // A call that rings or starts quiets the video; one started during a call plays on.
        if (st != CallManager::Idle && !m_callWasActive) m_video->pause();
        m_callWasActive = st != CallManager::Idle;
        // Our call's room, kept while the call runs (teardown clears the token
        // before it goes Idle). When a call we joined ends, the room list still
        // says "call in progress" there from while we were in it, so the header
        // holds back "Join call" in that room until a list fetched after our
        // leave lands (the leave-ack handler below), or kEndedCallHoldMs on.
        // A declined or missed ring never joined: its room keeps the offer.
        if (st != CallManager::Idle) {
            const QString t = m_callManager->callToken();
            if (!t.isEmpty()) m_ownCallToken = t;
            if (st == CallManager::Outgoing || st == CallManager::Connecting
                || st == CallManager::Active || st == CallManager::Reconnecting)
                m_ownCallJoined = true;
        } else if (!m_ownCallToken.isEmpty()) {
            if (m_ownCallJoined) {
                m_endedCallToken = m_ownCallToken;
                m_endedCallListsToSkip = -1;   // until our leave is acknowledged
                const quint32 gen = ++m_endedCallGen;
                QTimer::singleShot(kEndedCallHoldMs, this, [this, gen]() {
                    if (gen != m_endedCallGen || m_endedCallToken.isEmpty()) return;
                    m_endedCallToken.clear();
                    syncHeaderCallOffer();
                });
            }
            m_ownCallToken.clear();
            m_ownCallJoined = false;
        }
        m_header->setCallState(st);
        syncHeaderCallOffer();   // decided now, not at the next list refresh
        // 0.53.2 — keep the call-active stamp fresh so the install gate's post-call
        // grace measures time since the call TRULY ended, not the last transition.
        if (m_callManager->state() != CallManager::Idle
            || m_callManager->isScreenSharing())
            m_lastCallActiveMs = QDateTime::currentMSecsSinceEpoch();
        // Call over — the signaling session was pinned to the call's room for
        // the call's duration. Re-point it at whatever conversation the user
        // is actually viewing now, restoring its live push hints (typing,
        // instant refresh, active-viewer marker). Keying on m_activeConvToken
        // vs the signaling room covers BOTH ways the two can diverge: the user
        // navigated to another conversation DURING the call (guard in
        // onConversationSelected skipped the join), AND answering/placing a
        // call while viewing a different conversation (which moved signaling to
        // the call room with no navigation to defer). Idempotent no-op when
        // they already match (e.g. the user is viewing the call's own room).
        if (m_callManager->state() == CallManager::Idle
            && !m_activeConvToken.isEmpty()
            && m_activeConvToken != m_signaling->currentRoom()) {
            qInfo() << "MainWindow: call ended — restoring signaling room to viewed conversation"
                    << m_activeConvToken;
            m_signaling->joinRoom(m_activeConvToken);
        }
    });
    // A call ending may retry only an install the user accepted and a call
    // deferred. An automatic one stays with the countdown, which also waits
    // out the post-call grace, and a cancelled one waits for the user -- so a
    // call can no longer launch either past the idle and unsent-work gates, or
    // after "Cancel auto-install". Connected after the handler above, so
    // m_lastCallActiveMs is already fresh here.
    connect(m_callManager, &CallManager::stateChanged, this, [this]() {
        if (m_pendingInstallerPath.isEmpty()) return;
        switch (talq::onCallStateChanged(installGateInputs())) {
        case talq::CallStateInstallAction::RetryLaunch:
            maybeLaunchPendingInstaller();
            break;
        case talq::CallStateInstallAction::ResumeAutoCountdown:
            resumeAutoInstallCountdown();
            break;
        case talq::CallStateInstallAction::None:
            break;
        }
    });
    connect(m_callManager, &CallManager::durationChanged, this, [this]() {
        m_header->setCallDuration(m_callManager->callDuration());
        m_lastCallActiveMs = QDateTime::currentMSecsSinceEpoch();  // 0.53.2 — ~1s in-call heartbeat
    });

    // Clear any "in call" user-status automation. We listen to
    // callServerLeaveAcked (fires after the server has processed the
    // DELETE /call) rather than callEnded (fires synchronously, the
    // moment the user hangs up — at which point the server may still
    // be transitioning and DELETE /revert/call would 404). callEnded
    // closes the call UI immediately; the revert hooks the right
    // moment server-side. Idempotent if nothing was actually stuck.
    connect(m_callManager, &CallManager::callServerLeaveAcked, this,
            [this](bool revertStatus) {
        // CallManager decides (talq::planStatusRevertAtLeaveAck): not while a newer
        // call of ours is running ("add to call", #183, leaves a 1:1 call and starts
        // a group call at once, so this leave is acked with the group call already
        // joining, and the "In a call" status Talk sets now belongs to THAT call).
        // That revert is then owed and comes with the newer call's end, even when
        // that call never joined.
        if (m_userStatus && revertStatus) m_userStatus->revertStuckCall();
        // 0.40.15 — also re-poll peer user-statuses so the conversation
        // list / 1:1 header drops the "in a call" tag on the other party
        // immediately rather than waiting up to 60 s for the next poll.
        // The OTHER party's status reverts server-side independently
        // (their own TalQ does DELETE /revert/call), but the only thing
        // syncing it into our local conversation cache is the 60-s
        // status-poll timer in ConversationListModel. Fire one extra
        // poll right after our own leave-ack so a peer who just left
        // is reflected within ~one round-trip instead of a minute.
        if (m_conversations) m_conversations->refreshUserStatuses();
        // The room list's "call in progress" for the room we left is stale the
        // moment the server has our leave: if we were the last one in, the list
        // would show its call mark for a call that is over until the next
        // refresh, up to 30 s later. The header holds back "Join call" there
        // until this list lands: a list already on its way was asked for before
        // the server had our leave, so the one after it is the first to count.
        if (m_conversations) {
            if (!m_endedCallToken.isEmpty() && m_endedCallListsToSkip < 0)
                m_endedCallListsToSkip = m_conversations->isLoading() ? 1 : 0;
            m_conversations->refresh();
        }
        // Catch peers who leave a couple of seconds after we do
        // (a 2-party hang-up cascade): one more poll 4 s later. The room list
        // too: a call the other side ends just after us is over only then.
        QTimer::singleShot(4000, this, [this]() {
            if (m_conversations) m_conversations->refreshUserStatuses();
            if (m_conversations) m_conversations->refresh();
        });
    });

    // Call dialog (shows/hides automatically via CallManager::stateChanged).
    // Parent is nullptr ON PURPOSE: a Qt::Window with a QWidget parent is
    // an *owned* window on Windows and shares the owner's taskbar button,
    // so when another app covers the call window it can't be raised from
    // the taskbar. A parentless top-level gets its own taskbar button.
    // MainWindow is the app-lifetime singleton that holds this pointer;
    // it is deleted in ~MainWindow.
    m_callWindow = new CallWindow(m_callManager, m_api, nullptr);
    m_callWindow->setShiftStatus(m_auth->slot().isEmpty() ? m_shiftStatus : nullptr);
    // While a call rings only this small card is up; the call window opens on the answer.
    m_ringCard = new IncomingCallCard;
    m_ringCard->setTheme(m_themeId);
    connect(m_callManager, &CallManager::stateChanged, this, &MainWindow::followRing);
    connect(m_ringCard, &IncomingCallCard::answered, this, [this](bool withVideo) {
        if (!m_otherRing) {
            m_callManager->acceptCall(withVideo);
            return;
        }
        const OtherRing ring = *m_otherRing;
        m_otherAccounts->stopRinging();
        endOtherRing();
        m_answerAfterChange = withVideo;
        if (!changeAccount(ring.slot, ring.token)) m_answerAfterChange.reset();
    });
    connect(m_ringCard, &IncomingCallCard::declined, this, [this]() {
        if (m_otherRing) {
            m_otherAccounts->stopRinging();
            endOtherRing();
            return;
        }
        m_callLog->declined(m_callManager->callToken());   // first: declineCall() lets go of the token
        m_callManager->declineCall();
    });

    // 0.40.15 — "Open background settings…" entry on the in-call
    // BACKGROUND dropdown jumps to Settings → Audio & Video (tab 0,
    // home of the blur slider + image picker).
    connect(m_callWindow, &CallWindow::backgroundSettingsRequested,
            this, &MainWindow::openSettingsToBackgrounds);
    // Settings sync (#225): Off / Blur / Image picked in the call window's Background menu is a
    // local change of call_background; the controller compares the stored value, this only nudges.
    connect(m_callWindow, &CallWindow::backgroundPicked, this,
            [this]() { noteSettingsChange("call_background"); });

    // Update userId when logged in
    connect(m_auth, &AuthManager::userInfoChanged, this, [this]() {
        m_chatPainter->setMyUserId(m_auth->userId());
        // "Not heard yet" marks are kept per account (empty when signed out).
        m_chatPainter->setVoiceAccount(talq::accountScopeKey(m_auth->serverUrl(), m_auth->userId()));
    });

    // Unsent drafts belong to the SESSION, not the process. Without this they
    // would survive a logout and be restored into the next account's window on
    // the same machine — which is exactly the disclosure the "never persist
    // drafts" decision at the save/restore site exists to avoid. Same reasoning
    // as AuthManager dropping the capability set and server config on logout.
    connect(m_auth, &AuthManager::loggedInChanged, this, [this]() {
        if (m_auth && !m_auth->isLoggedIn()) {
            endVideo();      // streamed as this account
            // Transcripts were fetched as this account: every flow and the cache go.
            if (m_chatPainter) {
                m_chatPainter->transcripts()->clear();
                m_chatPainter->setFederatedRoom(false);
                // Voice cards' bars were measured from files this account fetched.
                m_chatPainter->waveforms()->clear();
            }
            m_composerDrafts.clear();   // of an account that only left the screen: parked by changeAccount()
            m_scheduledReplyQuotes.clear();   // another account's message text and author name
            if (m_composer) m_composer->clearText();
            // Sent-but-unconfirmed messages are the same kind of thing: still the
            // session's. Left alone they would be probed and re-POSTed with the NEXT
            // account's credentials, or redrawn in its window as its own message.
            // clearOutbox also deletes the copy kept on disk.
            if (m_messages && !m_auth->keepsSession()) m_messages->clearOutbox();
            // A voice message still being recorded is the session's as well. Left running it kept
            // the microphone open and the automatic install held, and stopping it later would
            // send it into a room of whoever signs in next. Nothing of it is kept.
            if (m_recorder && m_recorder->isRecording()) {
                qInfo() << "Voice message: recording discarded at logout after"
                        << m_recorder->elapsedMs() / 1000 << "s";
                m_recorder->cancel();
            }
        }
    });

    // A draft for a room that is no longer in the list (deleted, left, removed
    // from it on another device) can never be sent, but it would block the
    // automatic install until logout. countChanged is emitted after every
    // SUCCESSFUL list refresh and never on a failed one, so a network error
    // cannot empty the list and take real drafts with it.
    connect(m_conversations, &ConversationListModel::countChanged, this, [this]() {
        // What an earlier run left unsent goes back into the send outbox once the account's
        // conversation list is here (once per login; MessageListModel::restoreOutbox).
        if (m_messages && m_auth && m_auth->isLoggedIn())
            m_messages->restoreOutbox();
        // The chat a change of account was for.
        if (!m_openAfterChange.isEmpty() && m_auth->isLoggedIn() && m_conversations->rowCount() > 0)
            QTimer::singleShot(0, this, [this, token = std::exchange(m_openAfterChange, {}),
                                         answer = std::exchange(m_answerAfterChange, std::nullopt)]() {
                openConversation(token);
                if (answer) joinWhenConnected(token, *answer);
            });
        // A recording whose room has left the list (deleted, left or removed on another device)
        // has nowhere to go. An empty list proves nothing (startRoomPresent), so a glitch cannot
        // throw a recording away.
        if (m_recorder && m_recorder->isRecording()
            && !talq::voice::startRoomPresent(listedConversationTokens(), m_voiceStart.token))
            discardVoiceRecordingRoomGone();
        if (m_composerDrafts.isEmpty()) return;
        talq::dropDraftsForUnlistedRooms(m_composerDrafts, listedConversationTokens());
    });

    // Update NC/Talk version labels when server info arrives (async after login)
    connect(m_auth, &AuthManager::serverInfoChanged, this, [this]() {
        if (m_chatPainter && m_auth->isLoggedIn())
            m_chatPainter->transcripts()->refreshAvailability(true);
        refreshHome();
        // 0.65.3 — tell the topic model whether it may use the server's own
        // thread list. Same reason as the tag fetch below: this signal is the
        // first moment the capability set is known, and the model must not
        // call an endpoint an older server does not have.
        if (m_threads)
            m_threads->setThreadsCapable(m_auth->hasThreadsSupport());
        if (m_topicTabBar)
            m_topicTabBar->setThreadsCapable(m_auth->hasThreadsSupport());
        for (TopicListPanel *list : {m_topicColumn, m_topicPopup})
            if (list) list->setThreadsCapable(m_auth->hasThreadsSupport());
        // Same for the single-request message-context fetch behind
        // search-result and notification jumps.
        if (m_messages)
            m_messages->setContextCapable(
                m_auth->capabilities().supportsChatGetContext());
        // The user's two privacy settings, which live in the capabilities
        // config block and so were unreadable until 0.65.3. TalQ broadcast
        // typing, and both broadcast and displayed read status, regardless of
        // what the user had chosen on the server. Both default to sharing when
        // the server does not say, which is Talk's default and the historic
        // behaviour.
        if (m_signaling)
            m_signaling->setShareTypingStatus(m_auth->sharesTypingStatus());
        if (m_chatPainter)
            m_chatPainter->setShowReadStatus(m_auth->sharesReadStatus());
        // Where the user's uploads belong. TalQ hard-coded "Talk" and ignored
        // the folder they had actually configured on the server.
        if (m_messages)
            m_messages->setAttachmentFolder(m_auth->attachmentFolder());
        // Whether the server has a recording backend at all.
        if (m_callManager)
            m_callManager->setRecordingAvailable(m_auth->recordingAvailable());
        if (m_callManager)
            m_callManager->setRaiseHandAvailable(m_auth->hasCapability(QStringLiteral("raise-hand")));
        if (m_composer) {
            m_composer->setPollsAvailable(m_auth->capabilities().supportsPolls());
            m_composer->setPollDraftsAvailable(m_auth->capabilities().supportsPollDrafts());
            // "Send later" / "Manage scheduled…": Talk 23+ only.
            m_composer->setSchedulingAvailable(
                m_auth->capabilities().supportsScheduledMessages());
            // 0 (not advertised, or logged out) leaves the composer unrestricted.
            m_composer->setMaxMessageLength(m_auth->maxMessageLength());
        }
        // Capabilities have just been parsed — this is the first moment we know
        // whether the server supports Talk 24 tags. Fetching any earlier would
        // fire the request before the gate is known.
        refreshConversationTags();
    });

    // Auto-upgrade: a network manager of its own (#185, spec U1). ApiClient's sends
    // every request to the server's origin through the active way in, and an
    // organisation's update manifest and installers live on that origin: they must
    // never be rewritten to a door, so no installer ever crosses the mesh. Nothing
    // was lost by leaving ApiClient's manager: it sets no proxy or TLS options of
    // its own (Qt's application-wide proxy settings apply to both alike), and update
    // requests need none of its session cookies.
    m_updateChecker = new UpdateChecker(new QNetworkAccessManager(this), this);

    // Inbound-call screen-pop. start() is a no-op until the user pairs a
    // device, so this costs an unconfigured install nothing but the object.
    m_cti = new CtiService(this);
    m_cti->setTheme(m_themeId);
    // CtiService::statusChanged had ZERO subscribers in the entire tree: it was
    // emitted and heard by nobody, so even the Home PHONE tile could sit on a
    // stale answer indefinitely and a never-connecting client reported nothing
    // anywhere. Both surfaces are wired here, where m_cti finally exists.
    // (UniqueConnection needs a pointer-to-member slot -- a lambda trips a
    // debug-build assert.)
    connect(m_cti, &CtiService::statusChanged, this,
            &MainWindow::refreshHome, Qt::UniqueConnection);
    connect(m_cti, &CtiService::statusChanged, this,
            &MainWindow::refreshConnectionHealth, Qt::UniqueConnection);
    m_cti->start();
    // Same settings, same credential -- start it where CTI starts so a fresh
    // pairing takes effect without an app restart.
    if (m_shiftStatus) {
        // Home, the warning strip and Settings all listen to statusChanged.
        connect(m_shiftStatus, &ShiftStatusService::refused, m_cti, &CtiService::statusChanged);
        connect(m_cti, &CtiService::pairingSucceeded, m_shiftStatus, &ShiftStatusService::start);
        m_shiftStatus->start();
        observeShiftUsers();
    }

    connect(m_updateChecker, &UpdateChecker::updateAvailable,
            this, [this](const UpdateChecker::Manifest &m) {
        // Reset the self-heal one-shot ONLY when a genuinely new
        // version is offered. Periodic poll re-emits the same
        // manifest; without the version guard, an AV-quarantine
        // environment would silently re-download forever because
        // every re-emit cleared the flag.
        // 0.52.10 — the 5-min poll re-emits the SAME manifest. Gate both the
        // self-heal reset AND the auto-download (below) on a genuinely NEW
        // version, or the auto-installer re-pulls the same ~46 MB installer on
        // every poll until install/restart (the "downloads twice" Kalin saw).
        const bool isNewVersion = (m.version != m_lastOfferedVersion);
        if (isNewVersion) {
            m_updateRelaunchAttempted = false;
            m_lastOfferedVersion = m.version;
        }
        // An installer already waiting is for an older version. Drop it before
        // the banner offers the new one: its Install now would otherwise start
        // the old installer (one restart for an update that is already out of
        // date, then another), and downloading the new version deletes the old
        // file anyway. What the waiting install was travels with
        // m_replacedInstall to the download that replaces it. Done before any
        // download below starts, so the file removed is never one being written.
        const bool replacedHere = talq::newVersionReplacesWaitingInstaller(
            isNewVersion, !m_pendingInstallerPath.isEmpty());
        if (replacedHere)
            replaceWaitingInstaller();
        bool downloadStarted = false;
        // 0.52.14 — manual "Update now" in flight: cancel the up-to-date fallback,
        // tell the Settings button an update is on the way, and FORCE the download
        // ourselves. The auto-install acceptUpdate() below is gated on
        // autoInstall-enabled / not-cancelled / new-version, so without this an
        // update found via "Update now" with auto-install off (or a re-click of an
        // already-offered version) would never download — leaving the flag stuck
        // true and a later install skipping the idle countdown. acceptUpdate() is
        // idempotent (no-op unless a pending update exists; re-arms the download).
        if (m_userWantsImmediateInstall && m_updateNowChecking) {
            m_updateNowChecking = false;
            if (m_settingsDialog) m_settingsDialog->setUpdateNowStatus(tr("Update found — installing…"));
            if (m_updateChecker) m_updateChecker->acceptUpdate();
            downloadStarted = true;
        }
        m_pendingUpdateNotes = m.notes;
        // Append a "PRE-RELEASE" emphasis when the offered update came
        // from the beta channel — bold + separator dot, no inline hex
        // (anti-drift: typography carries the signal, not bespoke color).
        QString uText = tr("<b>Update available.</b> TalQ v%1 is ready "
                           "to install.").arg(m.version);
        if (m.prerelease)
            uText += QStringLiteral(" &nbsp;·&nbsp; <b>PRE-RELEASE</b>");
        m_updateLabel->setText(uText);
        m_updateProgress->hide();
        m_updateInstallBtn->setText(tr("Install now"));
        m_updateInstallBtn->show();
        // "Cancel auto-install" only while the countdown owns the install: the
        // button acts on m_autoInstallActive, so its text must follow it. Left as
        // it was, an install taken over by Update now (or replaced above) kept
        // offering a cancel that only hid the banner.
        m_updateLaterBtn->setText(m_autoInstallActive ? tr("Cancel auto-install")
                                                      : tr("Later"));
        m_updateLaterBtn->show();
        m_updateWhatsNewBtn->show();
        m_updateBannerActive = true;
        m_updateBanner->show();
        m_updateBanner->raise();    // ensure it's above sibling painters on Z-order

        // 0.40.4 — when auto-install is enabled (default ON), kick the
        // download immediately without waiting for a manual "Install
        // now" click. After download completes, onUpdateReadyToLaunch
        // parks the relaunch behind the idle gate. Manual buttons stay
        // visible during the download in case the user wants to cancel
        // the auto-flow for this session — the [Cancel auto-install]
        // path takes over once the download finishes. Auto-download
        // does NOT trigger again if the user already opted out for
        // this session -- unless the new version replaced an install the
        // user had accepted, which would otherwise be lost to it.
        const bool autoInstallEnabled = QSettings()
            .value(QStringLiteral("updates/autoInstall"), true).toBool();
        if (talq::downloadOfferedVersion(isNewVersion, autoInstallEnabled,
                                         m_autoInstallCancelledForSession,
                                         m_replacedInstall.kind)) {
            if (!downloadStarted) m_updateChecker->acceptUpdate();
            downloadStarted = true;
        }
        // Nothing is downloading for the install dropped above (a cancelled one,
        // or auto-install switched off since): it has nowhere to travel, and must
        // not attach itself to some later download the user starts.
        if (replacedHere && !downloadStarted)
            m_replacedInstall = talq::InstallRequest{};
    });
    connect(m_updateChecker, &UpdateChecker::downloadProgress,
            this, [this](qreal pct) {
        m_updateProgress->setValue(int(pct));
        m_updateProgress->show();
        m_updateInstallBtn->hide();
        m_updateLaterBtn->hide();
        m_updateWhatsNewBtn->hide();
        m_updateLabel->setText(tr("Downloading update\u2026"));
    });
    connect(m_updateChecker, &UpdateChecker::downloadFailed,
            this, [this](const QString &reason) {
        m_updateLabel->setText(tr("Update failed: %1").arg(reason));
        m_updateProgress->hide();
        m_updateInstallBtn->setText(tr("Retry"));
        m_updateInstallBtn->show();
        m_updateLaterBtn->setText(m_autoInstallActive ? tr("Cancel auto-install")
                                                      : tr("Later"));
        m_updateLaterBtn->show();
        m_updateWhatsNewBtn->hide();
        // A download that replaced a waiting install failed. That installer is
        // gone, so the request has nothing left to travel with; Retry is a new
        // click and lands like one.
        m_replacedInstall = talq::InstallRequest{};
        // 0.52.14 — a "Update now" request must not leave its flags armed if the
        // download fails (else a later completed download would skip the idle
        // countdown). Clear them and report back to the Settings button.
        if (m_userWantsImmediateInstall || m_updateNowChecking) {
            m_userWantsImmediateInstall = false;
            m_updateNowChecking = false;
            if (m_settingsDialog) m_settingsDialog->setUpdateNowStatus(tr("Update failed — try again"));
        }
    });
    connect(m_updateChecker, &UpdateChecker::readyToLaunch,
            this, &MainWindow::onUpdateReadyToLaunch);

    connect(m_updateInstallBtn, &QPushButton::clicked, this, [this]() {
        // 0.40.2 —if we're mid-auto-install countdown, "Install now"
        // bypasses the idle gate and triggers immediately. Otherwise
        // it's the classic "accept the offered update" path that kicks
        // off the download.
        // The same holds for ANY installer already downloaded and waiting --
        // above all one whose auto-install was cancelled, which launches only
        // on this click. Re-downloading it instead used to land it again as an
        // accepted (or even automatic) install rather than the explicit one the
        // user just asked for. A waiting installer is always for the version
        // the banner offers: a newer offer drops it (updateAvailable above), so
        // this click then downloads the newer one below. A launch that failed
        // twice clears the path, so its "Retry" still goes to the download too.
        if (!m_pendingInstallerPath.isEmpty()) {
            m_autoInstallActive = false;
            m_autoInstallTick.stop();
            m_updateLabel->setText(tr("Update downloaded — relaunching…"));
            m_updateInstallBtn->hide();
            m_updateLaterBtn->hide();
            m_updateWhatsNewBtn->hide();
            m_installKind = talq::kindAfterExplicitInstall(m_installKind);
            m_explicitInstallRequested = true;   // 0.53.2 — user clicked: skip the post-call grace
            maybeLaunchPendingInstaller();
            return;
        }
        m_updateChecker->acceptUpdate();
    });
    connect(m_updateLaterBtn, &QPushButton::clicked, this, [this]() {
        // 0.40.2 —during the auto-install wait the [Later] button is
        // relabelled "Cancel auto-install". Clicking it stops the
        // countdown for this session but keeps the banner up with the
        // classic [Install now] / [Later] choice so the user can still
        // install on their own schedule.
        if (m_autoInstallActive) {
            m_autoInstallActive = false;
            m_autoInstallCancelledForSession = true;
            m_autoInstallTick.stop();
            // The installer stays on disk but nothing starts it on its own any
            // more -- not a call ending, not the post-call grace. Only an
            // explicit Install now / Update now does.
            m_installKind = talq::kindAfterCancelAutoInstall(m_installKind);
            m_postCallGraceTimer.stop();
            m_installWaitingForCall = false;
            m_updateLabel->setText(
                tr("<b>Update ready.</b> Click <i>Install now</i> when "
                   "you're ready."));
            m_updateInstallBtn->setText(tr("Install now"));
            m_updateInstallBtn->show();
            m_updateLaterBtn->setText(tr("Later"));
            return;
        }
        m_updateBannerActive = false;
        m_updateBanner->hide();
        m_updateChecker->deferUpdate();
    });
    connect(m_updateCloseBtn, &QPushButton::clicked, this, [this]() {
        m_updateBannerActive = false;
        m_updateBanner->hide();
        m_updateChecker->deferUpdate();
    });
    connect(m_updateWhatsNewBtn, &QPushButton::clicked, this, [this]() { showReleaseNotes(m_pendingUpdateNotes); });

    m_updateChecker->start();
    // A minute in, once the installer that relaunched this session has exited and let go of its
    // file: remove the installers of this version and older that earlier updates left in the temp
    // folder (InstallerSweep.h). The one an install is waiting on and the one being downloaded
    // stay. Independent of the update settings: a manual update leaves its installer too.
    QTimer::singleShot(60'000, this, [this]() {
        if (m_updateChecker)
            m_updateChecker->sweepSpentInstallers(m_pendingInstallerPath);
    });

    m_stack->addWidget(m_chatPage);
}

void MainWindow::connectPollActions()
{
    // Wired after the composer exists: these lived in buildSearchBar(), which runs before the
    // composer is made, so both connects got a null sender and "Create a poll" did nothing.
    connect(m_composer, &ComposerWidget::createPollRequested, this, [this]() {
        if (!m_messages || m_messages->conversationToken().isEmpty()) return;
        const QString token = m_messages->conversationToken();
        auto *dlg = new PollComposerDialog(this);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        const int participantType = m_conversations->participantTypeForToken(token);
        dlg->setDraftsAvailable(m_auth && m_auth->capabilities().supportsPollDrafts()
            && (participantType == RoomParticipant::Owner
                || participantType == RoomParticipant::Moderator
                || participantType == RoomParticipant::GuestModerator));
        connect(dlg, &QDialog::accepted, this, [this, dlg, token]() {
            // Keep a poll made while a topic is open inside that topic, the
            // same way messages and file shares now do.
            const int threadId = m_messages ? m_messages->threadId() : 0;
            const bool draft = dlg->saveAsDraft();
            // Where the read marker stands before the poll's message moves it.
            int markerBefore = 0;
            const quint64 postTicket = m_messages ? m_messages->beginOwnPost(token, &markerBefore) : 0;
            m_api->createPoll(token, dlg->question(), dlg->options(),
                              dlg->resultMode(), dlg->maxVotes(), threadId,
                              [this, token, draft, threadId, markerBefore, postTicket](bool ok, const QJsonObject &data, int status) {
                if (m_messages)
                    m_messages->ownPostDone(token, postTicket);
                if (!ok) {
                    // Talk's code is mapped, never shown (TalkRefusalPolicy.h).
                    QString why;
                    switch (talq::classifyTalkRefusal(talq::TalkRequest::CreatePoll, status,
                                data.value(QStringLiteral("error")).toString().toStdString())) {
                    case talq::TalkRefusal::NoConnection:
                        why = tr("TalQ could not reach the server."); break;
                    case talq::TalkRefusal::DraftNeedsModerator:
                        why = tr("Only moderators can save a poll as a draft."); break;
                    case talq::TalkRefusal::NotAGroup:
                        why = tr("Polls can only be created in group conversations."); break;
                    case talq::TalkRefusal::QuestionTooLong:
                        why = tr("The question is too long."); break;
                    case talq::TalkRefusal::AnswersTooLong:
                        why = tr("The answers are too long."); break;
                    default:
                        break;
                    }
                    const QString what = draft ? tr("The draft could not be saved.")
                                               : tr("The poll could not be created.");
                    QMessageBox::warning(this, tr("Poll"),
                        why.isEmpty() ? what : what + QLatin1Char(' ') + why);
                    return;
                }
                // A draft posts nothing to the chat, so there is no new message
                // to refresh in for -- say it landed instead of looking inert.
                if (draft) {
                    QMessageBox::information(this, tr("Poll"),
                        tr("Saved as a draft. Open Poll drafts from the attachment menu to post it."));
                    return;
                }
                if (m_messages && m_messages->conversationToken() == token)
                    m_messages->refresh();
                // The poll's message moved the room's read marker to it: back below anything
                // not seen yet in another topic (the poll's id is not the message's, so 0).
                if (m_messages)
                    m_messages->holdBackAfterOwnPost(token, threadId, markerBefore);
            }, draft);
        });
        dlg->show();
    });

    connect(m_composer, &ComposerWidget::pollDraftsRequested, this, [this]() {
        if (!m_messages || m_messages->conversationToken().isEmpty() || !m_auth
            || !m_auth->capabilities().supportsPollDrafts()) return;
        const QString token = m_messages->conversationToken();
        const int participantType = m_conversations->participantTypeForToken(token);
        if (participantType != RoomParticipant::Owner
            && participantType != RoomParticipant::Moderator
            && participantType != RoomParticipant::GuestModerator) return;
        const int threadId = m_messages->threadId();
        auto *dlg = new PollDraftsDialog(m_api, token, threadId, this);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        connect(dlg, &QDialog::accepted, this, [this, token]() {
            if (m_messages && m_messages->conversationToken() == token)
                m_messages->refresh();
        });
        dlg->show();
    });
}

void MainWindow::buildSearchBar(QWidget *chatCol)
{
    m_searchBar = new QWidget(chatCol);
    m_searchBar->hide();
    auto *lay = new QHBoxLayout(m_searchBar);
    lay->setContentsMargins(8, 4, 8, 4);
    m_searchInput = new QLineEdit(m_searchBar);
    m_searchInput->setPlaceholderText(tr("Search in this conversation\u2026"));
    lay->addWidget(m_searchInput, 1);
    auto *closeBtn = new QPushButton("\u2715", m_searchBar);
    closeBtn->setFixedSize(28, 28);
    closeBtn->setFlat(true);
    connect(closeBtn, &QPushButton::clicked, this, [this]() {
        m_searchBar->hide();
        if (m_searchResults) m_searchResults->hide();
    });
    lay->addWidget(closeBtn);

    auto *v = qobject_cast<QVBoxLayout*>(chatCol->layout());
    if (v) v->insertWidget(0, m_searchBar);

    m_searchDebounce = new QTimer(this);
    m_searchDebounce->setSingleShot(true);
    m_searchDebounce->setInterval(300);
    connect(m_searchDebounce, &QTimer::timeout, this, &MainWindow::runSearchQuery);
    connect(m_searchInput, &QLineEdit::textChanged, this, [this](const QString &) {
        m_searchDebounce->start();
    });

    m_searchResults = new QListWidget(this);
    m_searchResults->setWindowFlags(Qt::Popup);
    m_searchResults->installEventFilter(this);   // typing goes back to the field (eventFilter)
    // Themed in restyleChrome() (called once during construction and again on
    // every theme switch) so Ctrl+D doesn't leave this popup on the old theme.

    connect(m_searchResults, &QListWidget::itemActivated, this, [this](QListWidgetItem *it) {
        int msgId = it->data(Qt::UserRole).toInt();
        if (msgId <= 0) return;
        m_searchResults->hide();
        m_topicPullToken.clear();   // the jump names the place (#182)
        // A cross-conversation hit carries its own room token. Open that room
        // first, then jump -- otherwise the id means nothing in the room the
        // user happens to be looking at.
        const QString hitToken = it->data(Qt::UserRole + 1).toString();
        if (!hitToken.isEmpty() && m_messages
            && hitToken != m_messages->conversationToken()) {
            openConversation(hitToken);
            // Give the room switch a beat to load before chasing the message;
            // loadHistoryUntil resolves it from there (one request now that the
            // context endpoint is used, so this is a short hop, not a page walk).
            QTimer::singleShot(500, this, [this, msgId]() { jumpToMessage(msgId); });
            return;
        }
        jumpToMessage(msgId);
    });

    connect(m_header, &HeaderPainter::searchRequested, this, [this]() {
        m_searchBar->show();
        m_searchInput->setFocus();
        m_searchInput->selectAll();
    });

    connect(m_header, &HeaderPainter::newTopicRequested, this, &MainWindow::createNewTopic);
    connect(m_header, &HeaderPainter::remindersRequested,
            this, &MainWindow::openUpcomingReminders);

    connect(m_header, &HeaderPainter::infoRequested,
            this, &MainWindow::openConversationInfo);

    // A click on the conversation's picture in the header: a one-to-one chat shows the
    // peer's, anything else the room's.
    connect(m_header, &HeaderPainter::pictureRequested, this,
            [this](int type, const QString &userId, const QString &token, const QString &name) {
        if (type == 1)
            showPicture(false, userId, name);
        else
            showPicture(true, token, name);
    });

    m_searchInput->installEventFilter(this);
}

void MainWindow::runSearchQuery()
{
    QString q = m_searchInput->text().trimmed();
    if (q.length() < 2 || !m_messages || m_messages->conversationToken().isEmpty()) {
        m_searchResults->hide();
        return;
    }
    QString token = m_messages->conversationToken();
    m_api->searchInConversation(token, q, this,
        [this, token, q](bool ok, const QVector<SearchHit> &hits) {
            if (!m_messages || m_messages->conversationToken() != token) return;
            // A late answer for a query that was changed, erased or closed since must not open the
            // list: as a Qt::Popup it holds the keyboard and the mouse while it is open.
            if (!m_searchBar->isVisible() || m_searchInput->text().trimmed() != q) return;
            if (!ok) { m_searchResults->hide(); return; }
            m_searchResults->clear();
            int limit = qMin(30, int(hits.size()));
            for (int i = 0; i < limit; ++i) {
                const SearchHit &h = hits[i];
                QString rowText = QStringLiteral("%1\n%2").arg(h.actorName, h.snippet);
                auto *it = new QListWidgetItem(rowText);
                it->setData(Qt::UserRole, h.messageId);
                m_searchResults->addItem(it);
            }
            if (m_searchResults->count() == 0) {
                // Zero hits used to just hide the popup — indistinguishable
                // from search being broken. Show a single disabled row
                // instead (same non-selectable-placeholder idiom as
                // SharePickerDialog's addEmptyPlaceholder; that helper has
                // internal linkage in SharePickerDialog.cpp so it can't be
                // called from here, but the pattern is replicated exactly).
                auto *empty = new QListWidgetItem(tr("No matches"));
                empty->setFlags(Qt::NoItemFlags);
                empty->setTextAlignment(Qt::AlignCenter);
                m_searchResults->addItem(empty);
            }
            QPoint p = m_searchInput->mapToGlobal(QPoint(0, m_searchInput->height()));
            m_searchResults->resize(m_searchInput->width(),
                                    qMin(6, m_searchResults->count()) * 46 + 8);
            m_searchResults->move(p);
            m_searchResults->show();

            // ...then the rest of the account. Searching only the open room
            // meant a message you remembered but could not place was simply
            // unfindable in TalQ. Appended rather than merged so the room you
            // are in still answers first, which is what you usually want.
            if (!m_auth || !m_auth->capabilities().supportsUnifiedSearch()) return;
            m_api->searchAllConversations(q, this,
                [this, token, q](bool gok, const QVector<SearchHit> &others) {
                    if (!gok || others.isEmpty()) return;
                    if (!m_messages || m_messages->conversationToken() != token) return;
                    if (!m_searchBar->isVisible() || m_searchInput->text().trimmed() != q)
                        return;   // user moved on
                    // Drop the "No matches" placeholder now that there ARE some.
                    if (m_searchResults->count() == 1
                        && m_searchResults->item(0)->flags() == Qt::NoItemFlags)
                        m_searchResults->clear();

                    auto *hdr = new QListWidgetItem(tr("In other conversations"));
                    hdr->setFlags(Qt::NoItemFlags);
                    m_searchResults->addItem(hdr);

                    int added = 0;
                    for (const SearchHit &h : others) {
                        if (h.conversationToken == token) continue;   // already listed above
                        // The user's own debug-log room is in no list (#193): its hits neither.
                        if (m_conversations && m_conversations->isHiddenRoom(h.conversationToken)) continue;
                        if (++added > 20) break;
                        const QString room = m_conversations
                            ? m_conversations->displayNameForToken(h.conversationToken)
                            : QString();
                        auto *it = new QListWidgetItem(
                            QStringLiteral("%1  ·  %2\n%3")
                                .arg(h.actorName,
                                     room.isEmpty() ? tr("another conversation") : room,
                                     h.snippet));
                        it->setData(Qt::UserRole, h.messageId);
                        it->setData(Qt::UserRole + 1, h.conversationToken);
                        m_searchResults->addItem(it);
                    }
                    if (added == 0) { delete m_searchResults->takeItem(m_searchResults->count() - 1); return; }
                    m_searchResults->resize(m_searchInput->width(),
                                            qMin(8, m_searchResults->count()) * 46 + 8);
                    m_searchResults->show();
                });
        });
}

bool MainWindow::eventFilter(QObject *obj, QEvent *event)
{
    // 0.40.16 — TalQ-input idle metric (see ctor comment). Fires for
    // every event flowing through our app event loop; we only timestamp
    // the user-actuated input types. Wheel + clicks + keystrokes; bare
    // MouseMove deliberately excluded so the mouse drifting across a
    // TalQ window edge doesn't reset the countdown.
    switch (event->type()) {
    case QEvent::MouseButtonRelease:
        if (QApplication::mouseButtons() == Qt::NoButton)
            m_buttonHeldBySynthesizedPress = false;
        break;
    case QEvent::Resize:
        if (obj == m_identityCol) refreshStatusIndicator();   // another width shows more or less of it
        break;
    default:
        break;
    }
    switch (event->type()) {
    case QEvent::MouseButtonPress:
        m_buttonHeldBySynthesizedPress =
            static_cast<QMouseEvent *>(event)->source() != Qt::MouseEventNotSynthesized;
        [[fallthrough]];
    case QEvent::KeyPress:
    case QEvent::Wheel:
        m_lastTalqInputMs = QDateTime::currentMSecsSinceEpoch();
        // bug 13 — local input is the clearest "user is back" signal; restore
        // an auto-set Away to Online immediately (no-op unless auto-away).
        if (m_userStatus)
            m_userStatus->tryRestoreFromAutoAway();
        break;
    default:
        break;
    }

    // The results list holds the keyboard while it is open (Qt::Popup). Its own keys (arrows,
    // page, Enter) stay with it, Escape closes it, and anything else closes it and goes on to the
    // search field, so typing and erasing never stop at the list.
    if (obj == m_searchResults && event->type() == QEvent::KeyPress && m_searchInput) {
        switch (static_cast<QKeyEvent*>(event)->key()) {
        case Qt::Key_Up: case Qt::Key_Down: case Qt::Key_PageUp: case Qt::Key_PageDown:
        case Qt::Key_Return: case Qt::Key_Enter:
            break;
        case Qt::Key_Escape:
            m_searchResults->hide();
            return true;
        default:
            m_searchResults->hide();
            QCoreApplication::sendEvent(m_searchInput, event);
            return true;
        }
    }
    // Escape in search input — close search bar
    if (obj == m_searchInput && event->type() == QEvent::KeyPress) {
        auto *k = static_cast<QKeyEvent*>(event);
        if (k->key() == Qt::Key_Escape) {
            m_searchBar->hide();
            if (m_searchResults) m_searchResults->hide();
            return true;
        }
    }
    if (obj == m_searchField) {
        if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::InputMethod
            || event->type() == QEvent::KeyPress)
            m_listSearch = event->type() != QEvent::KeyPress
                           || static_cast<QKeyEvent *>(event)->key() != Qt::Key_Escape;
    }
    if (obj == m_sidebarHost && (event->type() == QEvent::Resize || event->type() == QEvent::Move))
        placeSidebar();
    if (obj == m_sidebarCol && event->type() == QEvent::Enter && m_sidebarSqueezed && !m_peekTimer.isActive()) {
        m_peekTicks = 0;
        m_peekTimer.start();
    }
    // Avatar click -> open the status picker (Settings lives on the gear).
    if (obj == m_profileAvatarLabel && event->type() == QEvent::MouseButtonRelease) {
        const auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::RightButton) {
            showAccountsMenu(mouse->globalPosition().toPoint());
            return true;
        }
        if (accountsInMenu()) showAccountsMenu(m_profileAvatarLabel->mapToGlobal(QPoint(0, m_profileAvatarLabel->height() + 6)));
        else                  openStatusPopover();
        return true;
    }
    return QMainWindow::eventFilter(obj, event);
}

// Ctrl+Shift+L, the arrow, the pin, the filter menu, the edge dragged away. Opened, the list stays open, in
// every chat and after a restart, until it is made small again: then it goes on as before, which where the list
// follows the topics means small for the chat that is open.
void MainWindow::setSidebarSqueezed(bool on)
{
    using namespace talq::topicview;
    if (m_sidebarSqueezed == on && m_splitter->sizes().value(0) > 0) return;
    const QString followed = QStringLiteral("Sidebar/pinnedFromTopics");
    const bool follows = listMode(m_settings) == ListMode::WithTopics;
    if (follows && on) {
        m_listByHand = true;
        applyTopicView();
        return;
    }
    if (on && m_settings.value(followed, false).toBool()) {
        m_settings.setValue(listModeKey(), id(ListMode::WithTopics));
        m_listByHand = true;
    } else {
        m_settings.setValue(listModeKey(), id(on ? ListMode::Icons : ListMode::Full));
        m_listByHand.reset();
    }
    m_settings.setValue(followed, follows);
    noteSettingsChange("chat_list");
    applyTopicView();
}

// The list's looks and width; applyTopicView() decides which.
void MainWindow::showSidebarSqueezed(bool rail)
{
    endListPeek();
    m_sidebarSqueezed = rail;
    m_stripOn = rail && folderStripWanted();
    m_stripShown = m_stripOn ? FolderStrip::kWidth : 0;
    m_sidebar->setFolderStrip(m_stripOn);
    arrangeHeader();
    showListLooks(rail);
    placeSidebar();
    m_splitter->setCollapsible(0, !rail);
    m_sidebarHost->setMinimumWidth(rail ? railWidth() : talq::topicview::kListMin);
    m_sidebarHost->setMaximumWidth(rail ? railWidth() : 500);
    // Under the mouse already: it opens when that comes back, not now.
    m_peekArmed = !rail;
    m_peekTicks = 0;
    if (rail) m_peekTimer.start();
    else      m_peekTimer.stop();
}

void MainWindow::showListLooks(bool rail)
{
    // A search has no field there to show it or to clear it.
    if (rail && !m_searchField->text().isEmpty())
        m_searchField->clear();
    m_sidebar->setSqueezed(rail);

    for (QWidget *w : std::initializer_list<QWidget *>{ m_searchField, m_unreadBtn, m_filterBtn, m_railBtn })
        if (w) w->setVisible(!rail);
    m_identityCol->setVisible(!rail && !m_stripOn);
    nameChatList(rail);
    m_railSearchBtn->setVisible(rail);

    const bool open = !rail && m_sidebarSqueezed;   // only while the mouse is on it
    m_railBtn->setText(open ? QStringLiteral("\uE718") : QStringLiteral("\uE76B"));   // Pin, ChevronLeft
    const QString what = open ? tr("Keep the whole chat list open") : tr("Show icons and counters only");
    m_railBtn->setToolTip(what + QStringLiteral(" (Ctrl+Shift+L)"));
    m_railBtn->setAccessibleName(what);
    m_listAsRail = rail;
    if (rail) m_callsWanted = false;   // the next time it opens, it is the chats again
    applyCallsLook();
}

// The calls instead of the chats, or the chats again. Among the icons there is no room for them: the list opens.
void MainWindow::showCalls(bool on)
{
    m_callsWanted = on;
    if (on) {
        if (!m_searchField->text().isEmpty()) m_searchField->clear();
        m_callsList->setCallsAvailable(m_callManager && m_callManager->callsAvailable());
        m_callHistory->catchUp();
        if (m_listAsRail) {
            openList(true);          // draws the looks, and with them the calls
            m_peekTicks = 0;
            m_peekTimer.start();
        }
    }
    applyCallsLook();
}

void MainWindow::applyCallsLook()
{
    if (!m_callsList) return;
    const bool show = callsShown();
    if (show && m_searchField->hasFocus()) m_searchField->clearFocus();   // or it goes to whatever is next
    m_callsList->setVisible(show);
    m_sidebar->setVisible(!show);
    m_accountTabs->setVisible(m_accountCount > 1 && !show && !m_listAsRail
                              && talq::accounts::view(m_settings) == talq::accounts::View::List);
    placeCallsButton();
    m_callsBtn->setTheme(PainterTheme(m_themeId, 1.0), show);
    if (m_stripOn) nameChatList(m_listAsRail);
}

// Beside Home while the list is wide enough for the user's name as well; in a narrow one at the end of the search's row.
// While the calls show, that row has the way back, and the arrow that makes the list small is away: it was taken for it,
// and what it does is remembered.
void MainWindow::placeCallsButton()
{
    if (!m_callsBtn || !m_callsList) return;
    const bool stacked = m_sidebarSqueezed;
    const bool home = stacked || m_stripOn || m_sidebarCol->width() >= 330;
    if (home && m_callsBtn->parentWidget() != m_navBox)
        static_cast<QBoxLayout *>(m_navBox->layout())->insertWidget(0, m_callsBtn);
    else if (!home && m_callsBtn->parentWidget() != m_searchRow)
        m_searchRow->layout()->addWidget(m_callsBtn);
    m_callsBtn->show();
    const bool calls = callsShown();
    m_callsBack->setVisible(calls);
    QSizePolicy keep = m_railBtn->sizePolicy();
    keep.setRetainSizeWhenHidden(calls);     // or the phone button moves away under the mouse
    m_railBtn->setSizePolicy(keep);
    if (!m_listAsRail)
        for (QWidget *w : std::initializer_list<QWidget *>{ m_searchField, m_unreadBtn, m_filterBtn, m_railBtn }) w->setVisible(!calls);
    const int length = home ? 4 * 30 + 3 * 4 : 3 * 30 + 2 * 4;
    const QSize size = stacked ? QSize(30, length) : QSize(length, 30);
    if (m_navBox->size() != size) m_navBox->setFixedSize(size);
}

void MainWindow::callFromList(const QString &token)
{
    if (!m_callManager->callToken().isEmpty()) {
        if (m_callWindow) {
            m_callWindow->show();
            m_callWindow->raise();
            m_callWindow->activateWindow();
        }
        return;
    }
    Conversation c;
    if (!m_conversations->conversationForToken(token, &c)) return;
    if (c.type != Conversation::OneToOne && !c.hasCall) {
        QMessageBox ask(QMessageBox::NoIcon, tr("Call"), tr("Call %1?").arg(c.displayName.toHtmlEscaped()), QMessageBox::Cancel, this);
        ask.setInformativeText(tr("This rings everyone in the group."));
        QPushButton *yes = ask.addButton(tr("Call"), QMessageBox::AcceptRole);
        ask.setDefaultButton(yes);
        ask.exec();
        if (ask.clickedButton() != yes) return;
    }
    // The chat first, as "Call" in the chat list's menu does.
    openConversation(token);
    QTimer::singleShot(250, this, [this, token]() {
        startVoiceCall(token);
    });
}

void MainWindow::startVoiceCall(const QString &token)
{
    if (!m_callManager->callToken().isEmpty()) return;
    Conversation c;   // the call window says whom it calls
    if (m_conversations->conversationForToken(token, &c))
        m_callManager->setRemotePeerInfo(c.displayName, c.type == Conversation::OneToOne ? c.name : QString());
    m_callManager->startCall(token, /*video*/false);
}

void MainWindow::arrangeHeader()
{
    auto *top = static_cast<QHBoxLayout *>(m_profileBar->layout());
    const auto put = [](QHBoxLayout *row, QWidget *w) {
        if (w->parentWidget() != row->parentWidget()) w->setParent(row->parentWidget());
        row->removeWidget(w);
        row->addWidget(w);
        w->show();
    };
    // Side by side over the whole list, one under the other at the foot of the icons.
    const bool stacked = m_sidebarSqueezed;
    static_cast<QBoxLayout *>(m_navBox->layout())->setDirection(stacked ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    placeCallsButton();
    if (m_stripOn) {
        // The user is on the strip; here stands whose chats these are.
        m_folderStrip->setHead(m_profileAvatarLabel);
        m_folderStrip->setFoot(m_navBox);
    } else {
        m_folderStrip->setHead(nullptr);
        m_folderStrip->setFoot(nullptr);
        if (m_profileAvatarLabel->parentWidget() != m_profileBar) {
            m_profileAvatarLabel->setParent(m_profileBar);
            top->insertWidget(0, m_profileAvatarLabel, 0, Qt::AlignLeft | Qt::AlignVCenter);
            m_profileAvatarLabel->show();
        }
    }
    if (!m_stripOn) {
        if (m_sidebarSqueezed) {
            auto *under = static_cast<QHBoxLayout *>(m_listFoot->layout());
            if (m_navBox->parentWidget() != m_listFoot) m_navBox->setParent(m_listFoot);
            under->insertWidget(0, m_navBox);
            m_navBox->show();
        } else {
            put(top, m_navBox);
        }
    }
    put(top, m_railBtn);
    m_listFoot->setVisible(m_sidebarSqueezed && !m_stripOn);
    const PainterTheme t(m_themeId);
    for (StatusDot *dot : { m_statusDot, m_otherDot }) dot->setRingColor(m_stripOn ? t.bgPrimary : t.bgSidebar);
}

void MainWindow::nameChatList(bool rail)
{
    QString name = tr("All chats");
    const QString shown = m_sidebar->shownFolder();
    for (const FolderStrip::Item &it : m_folderStrip->items())
        if (it.id == shown && it.id != QLatin1String(SidebarPainter::kAllChats)) name = it.name;
    // Over the icons a small word, in the middle of them; over the open list its title.
    if (m_callsWanted) name = tr("Calls");
    m_listTitle->setText(rail ? tr("Chats") : name);
    m_listTitle->setFixedWidth(rail ? talq::topicview::kRailWidth : QWIDGETSIZE_MAX);
    m_listTitle->setMinimumWidth(rail ? talq::topicview::kRailWidth : 0);
    m_listTitle->setAlignment(rail ? Qt::AlignCenter : Qt::AlignLeft | Qt::AlignVCenter);
    m_listTitle->setVisible(m_stripOn);
    if (!m_stripOn) rail = false;
    m_profileBar->layout()->setContentsMargins(!m_stripOn ? 20 : rail ? 0 : 22, 9, m_stripOn && rail ? 0 : 10, 9);
    const PainterTheme t(m_themeId);
    m_listTitle->setStyleSheet(QStringLiteral("color:%1;font-size:%2px;font-weight:600;")
        .arg((rail ? t.textSecondary : t.textPrimary).name(), rail ? QStringLiteral("11") : QStringLiteral("15")));
}

void MainWindow::placeSidebar()
{
    QRect pane(m_sidebarHost->mapTo(m_chatPage, QPoint(0, 0)), m_sidebarHost->size());
    // The folders first, then the chats: in the same pane, so the splitter knows one width.
    m_folderStrip->setGeometry(pane.x() + m_stripShown - FolderStrip::kWidth, pane.y(), FolderStrip::kWidth, pane.height());
    m_folderStrip->setVisible(m_stripShown > 0);
    pane.setLeft(pane.left() + m_stripShown);
    m_sidebarCol->setGeometry(pane.x(), pane.y(), qMax(pane.width(), m_openWidth), pane.height());
    placeCallsButton();
    const bool over = m_openWidth > pane.width() && m_openShown > 0;
    // What a shrinking mask uncovers is repainted through the parent, and that passes over a child that paints its whole
    // ground itself (WA_OpaquePaintEvent): slices of the list stayed on the home page.
    const int covered = over ? m_openShown : pane.width();
    if (covered < m_openCovered) {
        const QRect bare(pane.x() + covered, pane.y(), m_openCovered - covered + talq::EdgeShadow::kWidth, pane.height());
        for (QWidget *w : m_chatPage->findChildren<QWidget *>())
            if (w->testAttribute(Qt::WA_OpaquePaintEvent) && w->isVisible() && !m_sidebarCol->isAncestorOf(w))
                w->update(QRect(w->mapFrom(m_chatPage, bare.topLeft()), bare.size()));
    }
    m_openCovered = covered;
    if (over && m_openShown < m_openWidth) m_sidebarCol->setMask(QRegion(0, 0, m_openShown, pane.height()));
    else                                   m_sidebarCol->clearMask();
    m_openShadow->setGeometry(pane.x() + m_openShown, pane.y(), talq::EdgeShadow::kWidth, pane.height());
    m_openShadow->setVisible(over && m_openShown > pane.width());
    if (m_listGrip) {   // not yet while the window is built
        m_listGrip->setGeometry(pane.right() + 1 - talq::EdgeGrip::kWidth, pane.y(), talq::EdgeGrip::kWidth, pane.height());
        m_listGrip->setVisible(!m_sidebarSqueezed);
        m_listGrip->raise();
    }
}

bool MainWindow::folderStripWanted() const
{
    return m_sidebar && m_folders && m_sidebar->groupMode() == SidebarPainter::GroupFolders
        && !m_folders->state().folders.isEmpty() && !m_sidebar->together();
}

int MainWindow::railWidth() const
{
    return talq::topicview::kRailWidth + (folderStripWanted() ? FolderStrip::kWidth : 0);
}

void MainWindow::refreshFolderStrip()
{
    if (!m_folderStrip || !m_sidebarHost || !m_splitter) return;
    if (m_sidebarSqueezed && folderStripWanted() != (m_stripShown > 0) && !m_glide) {
        showSidebarSqueezed(true);      // the folders came or went
        applyTopicView();
    }
    if (!folderStripWanted()) return;
    const talq::FolderState &s = m_folders->state();
    QVector<FolderStrip::Item> items;
    items.append({ QString::fromLatin1(SidebarPainter::kAllChats), tr("All"), QStringLiteral("\uE8F2"), m_sidebar->allRollup() });
    for (int i = 0; i < s.folders.size(); ++i)
        items.append({ s.folders[i].id, s.folders[i].name,
                       talq::foldericons::glyph(talq::foldericons::iconOf(m_settings, s.folders[i].id, s.folders[i].name)),
                       m_sidebar->stripRollup(i) });
    if (m_sidebar->stripRollup(talq::kFolderOther).count > 0 || m_sidebar->shownFolder().isEmpty())
        items.append({ QString(), tr("Other"), QStringLiteral("\uE8FD"), m_sidebar->stripRollup(talq::kFolderOther) });
    const QString in = s.assign.value(m_activeConvToken);
    m_folderStrip->setItems(items, m_sidebar->shownFolder(),
                            m_activeConvToken.isEmpty() ? QStringLiteral("-") : talq::folderIndexOf(s, in) >= 0 ? in : QString());
    nameChatList(!m_listOpen);
}

// Every row keeps its place and the list is drawn at its full width from the start: only more or less of
// it shows, and the names fade in. Nothing beside it moves.
void MainWindow::openList(bool open)
{
    if (m_listOpen == open) return;
    const int rail = talq::topicview::kRailWidth;
    m_listSearch = false;
    // Over the topics it covers exactly them: a slice of cut words and a second set of buttons is no help.
    if (open) m_openWidth = qMax(fullSidebarWidth(), rail + 1 + (m_topicColumn->isVisible() ? m_topicColumn->width() : 0));
    else if (m_searchField->hasFocus() && m_composer) m_composer->setFocus();   // the field goes away
    talq::ListFade *fade = nullptr;
    if (m_openAnim) {               // turned back half way
        m_openAnim->disconnect(this);
        m_openAnim->deleteLater();
        m_openAnim = nullptr;
        dropListFade();
    } else if (open) {
        const QPixmap before = m_sidebarCol->grab();
        showListLooks(false);
        m_openShown = rail;
        placeSidebar();
        m_openShadow->raise();
        m_sidebarCol->raise();
        fade = new talq::ListFade(before, PainterTheme(m_themeId, 1.0).bgSidebar, m_sidebarCol);
    }
    m_listOpen = open;
    const auto done = [this, open, fade]() {
        delete fade;
        if (open) return;
        m_openWidth = m_openShown = 0;
        showListLooks(true);
        placeSidebar();
    };
    const int from = m_openShown, to = open ? m_openWidth : rail;
    if (talq::animationsOff(m_settings.value(QStringLiteral("reduceMotion"), false).toBool())) {
        m_openShown = to;
        placeSidebar();
        done();
        return;
    }
    m_openAnim = new QVariantAnimation(this);
    m_openAnim->setStartValue(0.0);
    m_openAnim->setEndValue(1.0);
    m_openAnim->setDuration(open ? 170 : 140);
    m_openAnim->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_openAnim, &QVariantAnimation::valueChanged, this, [this, from, to, fade](const QVariant &v) {
        m_openShown = qRound(from + (to - from) * v.toReal());
        placeSidebar();
        if (fade) fade->setProgress(v.toReal());
    });
    connect(m_openAnim, &QVariantAnimation::finished, this, [this, done]() {
        m_openAnim->deleteLater();
        m_openAnim = nullptr;
        done();
    });
    m_openAnim->start();
}

void MainWindow::dropListFade()
{
    for (QWidget *w : m_sidebarCol->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly))
        if (dynamic_cast<talq::ListFade *>(w)) delete w;
}

void MainWindow::endListPeek()
{
    if (m_openAnim) {
        m_openAnim->disconnect(this);
        m_openAnim->deleteLater();
        m_openAnim = nullptr;
    }
    dropListFade();
    m_listOpen = false;
    m_openWidth = m_openShown = 0;
    placeSidebar();
}

// A timer and not the leave event alone: a menu or a drag takes the mouse away without its having gone.
void MainWindow::checkListPeek()
{
    const QPoint at = m_sidebarCol->mapFromGlobal(QCursor::pos());
    const bool on = m_sidebarCol->isVisible() && QRect(0, 0, m_listOpen ? m_openWidth : m_sidebarCol->width(),
                                                       m_sidebarCol->height()).contains(at);
    if (!m_listOpen) {
        if (!on) {
            m_peekArmed = true;
            m_peekTimer.stop();
        } else if (m_peekArmed && !m_glide && isActiveWindow() && QGuiApplication::mouseButtons() == Qt::NoButton
                   && !QApplication::activePopupWidget() && ++m_peekTicks >= 2) {
            m_peekTicks = 0;
            openList(true);
        }
        return;
    }
    // A folder was clicked: the mouse is on the strip, and going on to the list.
    const bool onStrip = m_stripOn && QRect(-m_stripShown, 0, m_stripShown, m_sidebarCol->height()).contains(at);
    const bool held = on || onStrip || QApplication::activePopupWidget() || QApplication::activeModalWidget()
        || QGuiApplication::mouseButtons() != Qt::NoButton || m_sidebar->isDragInProgress()
        // Another window in front is no end of a search: its text would be lost.
        || (m_listSearch && (m_searchField->hasFocus() || !isActiveWindow()));
    m_peekTicks = held ? 0 : m_peekTicks + 1;
    if (m_peekTicks >= 3) {
        m_peekTicks = 0;
        openList(false);
    }
}

// The chat list and the topics change their widths together, so that the messages move once and stay
// put while the two lists slide past each other. Short, and it never bounces.
void MainWindow::glideTo(bool rail, bool column, int list, int topics)
{
    const int total = m_splitter->width();
    const QList<int> from = m_splitter->sizes();
    const bool columnNow = m_topicColumn->isVisibleTo(m_splitter);
    const int both = list + topics;
    // The topics come or go as the chat list changes: what one gives the other takes.
    const bool exchange = column != columnNow && rail != m_sidebarSqueezed;
    const int topicsFrom = columnNow ? from.value(1) : 0;
    const int listFrom = !exchange ? from.value(0) : columnNow ? qMin(from.value(0), both) : both;

    const int stripFrom = m_stripShown;
    talq::ListFade *fade = nullptr;
    if (rail != m_sidebarSqueezed && m_listOpen) {
        // Open under the mouse, and now to stay: it is as it will be, only its pane grows under it.
        showSidebarSqueezed(rail);
        m_openWidth = m_openShown = list;
        placeSidebar();
    } else if (rail != m_sidebarSqueezed) {
        const QPixmap before = m_sidebarCol->grab();
        showSidebarSqueezed(rail);
        fade = new talq::ListFade(before, PainterTheme(m_themeId, 1.0).bgSidebar, m_sidebarCol);
    }
    const int listMin = m_sidebarHost->minimumWidth(), listMax = m_sidebarHost->maximumWidth();
    // 1, not 0: with none set the splitter asks the contents.
    m_sidebarHost->setMinimumWidth(1);
    m_sidebarHost->setMaximumWidth(QWIDGETSIZE_MAX);
    m_topicColumn->setMinimumWidth(1);
    m_topicColumn->setVisible(column || columnNow);

    const int stripTo = m_stripShown;
    m_stripShown = stripFrom;

    m_glideEnd = [=, this]() {
        delete fade;
        m_stripShown = stripTo;
        m_sidebarHost->setMinimumWidth(listMin);
        m_sidebarHost->setMaximumWidth(listMax);
        m_topicColumn->setMinimumWidth(talq::topicview::kColumnMin);
        m_topicColumn->setVisible(column);
        m_splitter->setSizes({ list, topics, qMax(1, m_splitter->width() - list - topics) });
        if (!m_listOpen && !m_openAnim) m_openWidth = m_openShown = 0;
        placeSidebar();
    };
    const auto step = [=, this](qreal t) {
        const int l = qRound(listFrom + (list - listFrom) * t);
        const int k = exchange ? both - l : qRound(topicsFrom + (topics - topicsFrom) * t);
        m_stripShown = qRound(stripFrom + (stripTo - stripFrom) * t);
        m_splitter->setSizes({ l, k, qMax(1, total - l - k) });
        if (stripFrom != stripTo) placeSidebar();
        if (fade) fade->setProgress(t);
    };
    m_glideColumn = column;
    m_glideTotal = total;
    m_glide = new QVariantAnimation(this);
    m_glide->setStartValue(0.0);
    m_glide->setEndValue(1.0);
    m_glide->setDuration(220);
    m_glide->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_glide, &QVariantAnimation::valueChanged, this, [step](const QVariant &v) { step(v.toReal()); });
    connect(m_glide, &QVariantAnimation::finished, this, &MainWindow::endGlide);
    step(0);
    m_glide->start();
}

void MainWindow::endGlide()
{
    if (!m_glide) return;
    QVariantAnimation *done = std::exchange(m_glide, nullptr);
    done->disconnect(this);
    done->stop();
    done->deleteLater();
    if (const auto end = std::exchange(m_glideEnd, {})) end();
    pushTopicsToList();   // the column is there, or gone, only now
}

int MainWindow::fullSidebarWidth() const
{
    return qBound(talq::topicview::kListMin, m_settings.value(QStringLiteral("Sidebar/width"), 280).toInt(), 500);
}

void MainWindow::topicPicked(int threadId, const QString &title)
{
    m_topicPullToken.clear();   // the user picked the tab, so the room no longer moves by itself (#182)
    if (threadId <= 0) closeThread();
    else               openThread(threadId, title);
}

void MainWindow::setTopicColumnWanted(bool column)
{
    using namespace talq::topicview;
    setViewFor(m_settings, m_activeConvToken, column ? View::Column : View::Bar);
    applyTopicView();
    if (column && !m_topicColumn->isVisible())
        showToastFor(tr("Too narrow here. The topics move beside the messages when the window is wider, "
                        "or the chat list shows icons only (Ctrl+Shift+L)."), 5000);
}

void MainWindow::applyTopicView()
{
    if (!m_topicColumn || !m_topicTabBar || !m_splitter) return;
    using namespace talq::topicview;
    if (m_splitterSaveDebounce && m_splitterSaveDebounce->isActive()) return;   // an edge is being dragged: it calls here
    const bool columnNow = m_glide ? m_glideColumn : m_topicColumn->isVisibleTo(m_splitter);
    // Under the chat in the list: the column only while the list is icons by choice, where there is no room for them.
    const bool inList = topicsInList();
    bool wanted = m_showTopics && (inList ? listMode(m_settings) == ListMode::Icons || m_listByHand.value_or(false)
                                          : viewFor(m_settings, m_activeConvToken) == View::Column);
    // A chat without topics has neither: its first one is started from the header. Between two chats that have
    // them the column, or the bar, stays where it is while the new one's topics load.
    const bool any = m_threads->hasTopics();
    bool bar = m_showTopics && (any || (m_threads->isLoading() && !m_topicTabBar->isHidden()));
    m_header->setOffersTopic(m_showTopics && !any && !m_threads->isLoading());
    if (wanted && !m_threads->hasTopics())
        wanted = columnNow && m_threads->isLoading();

    const int total = m_splitter->width();
    const Layout now = layoutFor(total, fullSidebarWidth(), listMode(m_settings), m_listByHand, wanted, railWidth());
    // In the list, but it is icons and there is no room beside it for the column: the bar, or they would be nowhere.
    if (inList && !(now.rail && !now.column)) bar = false;
    if (m_glide) {
        if (now.rail == m_sidebarSqueezed && now.column == m_glideColumn && total == m_glideTotal)
            return;      // on its way there; opening a chat asks several times
        endGlide();      // somewhere else: from where it was going
    }
    const int list = now.rail ? railWidth() : fullSidebarWidth();
    const int topics = !now.column ? 0 : columnWidth(total, list,
        m_settings.value(QStringLiteral("Topics/columnWidth"), kColumnDefault).toInt());
    const bool dragged = m_splitter->sizes().value(0) == 0;
    if (now.rail != m_sidebarSqueezed || now.column != columnNow) {
        const bool glide = m_chatMode && isVisible() && !isMinimized() && total > 0 && !dragged
            && m_stack->currentWidget() == m_chatPage
            && !talq::animationsOff(m_settings.value(QStringLiteral("reduceMotion"), false).toBool());
        m_topicTabBar->setVisible(bar && !now.column);
        if (now.column && !columnNow) m_topicPopup->hide();
        if (glide) {
            glideTo(now.rail, now.column, list, topics);
            return;
        }
    }
    if (now.rail != m_sidebarSqueezed || dragged)
        showSidebarSqueezed(now.rail);
    m_topicTabBar->setVisible(bar && !now.column);
    if (now.column != columnNow)
        m_topicColumn->setVisible(now.column);
    const QList<int> sizes = m_splitter->sizes();
    if (sizes.value(0) != list || (now.column && sizes.value(1) != topics))
        m_splitter->setSizes({ list, topics, qMax(1, total - list - topics) });
    pushTopicsToList();
}

void MainWindow::openTopicList()
{
    if (!m_showTopics || !m_threads || !m_threads->hasTopics()) return;
    if (m_topicColumn->isVisible()) {
        m_topicColumn->focusSearch();
        return;
    }
    if (m_topicPopup->isVisible()) { m_topicPopup->hide(); return; }
    const QWidget *area = m_chatPage;
    m_topicPopup->popupUnder(m_topicTabBar->listButtonGlobalRect(),
                             QRect(area->mapToGlobal(QPoint(0, 0)), area->size()));
}

// The next topic (or General) with something new, in the order shown, round the end. Silenced topics
// do not call for anybody, so they are passed over.
void MainWindow::goToUnreadTopic(int direction)
{
    if (!m_showTopics || !m_threads) return;
    const int n = m_threads->rowCount();
    int at = 0;
    for (int i = 0; i < n; ++i)
        if (m_threads->index(i).data(ThreadListModel::ThreadIdRole).toInt() == m_activeThreadId) at = i;
    for (int step = 1; step < n; ++step) {
        const QModelIndex idx = m_threads->index(((at + direction * step) % n + n) % n);
        if (idx.data(ThreadListModel::UnreadCountRole).toInt() <= 0
            || idx.data(ThreadListModel::NotificationLevelRole).toInt() == 3)
            continue;
        topicPicked(idx.data(ThreadListModel::ThreadIdRole).toInt(), idx.data(ThreadListModel::TitleRole).toString());
        return;
    }
}

void MainWindow::showFollowedTopics()
{
    auto *dlg = new SubscribedTopicsDialog(m_api, m_conversations, this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    connect(dlg, &SubscribedTopicsDialog::topicChosen, this,
            [this](const QString &token, int threadId) {
        m_topicPullToken.clear();   // a topic was named: nothing may move the view elsewhere
        // The room opens in General on its way to the topic. General is on screen only for
        // that moment: it must not count as read (its first page and refresh would mark it
        // seen and move the room's read marker past its unread messages).
        if (m_messages)
            m_messages->suspendReadsForTopicOpen(token);
        openConversation(token);
        // The topic bar is rebuilt by the conversation switch, so the
        // selection has to wait for it rather than race it.
        QTimer::singleShot(500, this, [this, token, threadId]() {
            // Not in another room the user went to meanwhile: the topic is not there.
            if (m_threads && m_activeConvToken == token) {
                // The title comes from the model now that the bar has rebuilt. openThread
                // selects the topic itself, after the view has placed its "New messages"
                // divider (selecting first would mark the topic seen before that).
                openThread(threadId, m_threads->titleForThread(threadId));
            }
            if (m_messages)
                m_messages->resumeReads(token);
        });
    });
    dlg->show();
}

void MainWindow::applyRoomGuards()
{
    if (!m_composer || !m_conversations) return;

    Conversation c;
    const bool known = !m_activeConvToken.isEmpty()
                       && m_conversations->conversationForToken(m_activeConvToken, &c);
    if (!known) {
        m_composer->setPostBlockedReason(QString());
        if (m_chatPainter) m_chatPainter->setTaskBoxRoom(true, false);
        if (m_roomNoticeBar) m_roomNoticeBar->hide();
        return;
    }

    // Can this user post here? The server is the judge and says so per room
    // (`readOnly`, and `permissions` = their effective mask); asking it by
    // sending a message means typing the message first. An absent field reads
    // as "allowed", so an older server is unchanged.
    QString reason;
    const talq::PostBlock block = talq::postBlock(c.attributes, c.readOnly, c.hasPermissions,
                                                  c.permissions);
    // An edit needs the same right as a post (spreed: RequirePermission CHAT,
    // RequireReadWriteConversation), so a task box can be ticked only where the
    // user could post; Note to self has no edit age limit.
    if (m_chatPainter)
        m_chatPainter->setTaskBoxRoom(block == talq::PostBlock::None,
                                      c.type == Conversation::NoteToSelf);
    switch (block) {
    case talq::PostBlock::None:
        break;
    case talq::PostBlock::ReadOnly:
        reason = tr("This conversation is read-only.");
        break;
    case talq::PostBlock::ChannelModeratorsOnly:
        reason = talq::isAnnouncementRoom(c.attributes)
            ? tr("Only moderators can post in this announcement.")
            : tr("Only moderators can post in this channel.");
        break;
    case talq::PostBlock::NoPermission:
        reason = tr("You do not have permission to post here.");
        break;
    }
    m_composer->setPostBlockedReason(reason);

    // A classified room that a call has queued for automatic deletion.
    if (!m_roomNoticeBar) return;
    if (c.objectType != QLatin1String("classified")) {
        m_roomNoticeBar->hide();
        return;
    }
    const qint64 retention = m_auth ? m_auth->configInt(QStringLiteral("conversations"),
                                                        QStringLiteral("retention-classified"), 0) : 0;
    const qint64 at = talq::classifiedDeleteAt("classified", c.lastActivity, retention);
    const int pt = c.participantType;
    const bool moderator = (pt == RoomParticipant::Owner || pt == RoomParticipant::Moderator
                            || pt == RoomParticipant::GuestModerator);
    const bool canKeep = moderator && m_auth && m_auth->capabilities().supportsUnbind();
    QString text;
    if (at > 0) {
        const QString when = QLocale().toString(QDateTime::fromSecsSinceEpoch(at).date(),
                                                QLocale::LongFormat);
        text = tr("A call has taken place here, so this classified conversation will be "
                  "deleted from about %1 unless someone writes in it before then.").arg(when);
    } else {
        text = tr("A call has taken place here, so this classified conversation will be "
                  "deleted automatically after a period without activity.");
    }
    text += canKeep ? QString() : QLatin1Char(' ') + tr("Ask a moderator to keep it.");
    m_roomNoticeLabel->setText(text);
    m_roomNoticeKeepBtn->setVisible(canKeep);
    m_roomNoticeBar->show();
}

void MainWindow::syncHeaderCallOffer()
{
    if (!m_header || !m_conversations || !m_callManager) return;

    Conversation c;
    const bool known = !m_activeConvToken.isEmpty()
                       && m_conversations->conversationForToken(m_activeConvToken, &c);
    // Our own call in this room has just ended: the list we hold was fetched
    // while we were in it, so its "call in progress" may have been only ours.
    // Not believed until a list fetched after our leave lands (stateChanged and
    // leave-ack handlers); a call the others are still in comes back with it.
    const bool ownCallJustEnded = !m_endedCallToken.isEmpty()
                                  && m_endedCallToken == m_activeConvToken;
    const bool running = known && c.hasCall && !ownCallJustEnded;
    m_header->setCallInProgress(running, running ? c.callStartTime : 0);
    // canStartCall limits STARTING a call only; Talk lets every member join one
    // that is running. An unknown room keeps the old answer (calls offered).
    m_header->setCallsAvailable(m_callManager->callsAvailable()
                                && (!known || c.canStartCall || running));
}

void MainWindow::onConversationSelected(const QString &token, const QString &name,
                                         const QString &userId, int convType,
                                         const QString &userStatus,
                                         const QString &statusMessage,
                                         const QString &statusIcon)
{
    if (m_chatPainter->selectionMode())
        m_chatPainter->exitSelectionMode();

    // Opening another room (a topic in another room comes through here first) leaves the one a
    // recording started in: it ends and goes there. Judged on the START room's token, because this
    // handler re-fires on every sidebar refresh for the room already open.
    if (m_recorder && talq::voice::navigationEndsRecording(m_recorder->isRecording(),
                                                           m_voiceStart, token))
        endVoiceRecording(talq::voice::Place{token, 0});

    // 0.65.3 — per-conversation composer drafts.
    //
    // The composer used to be cleared ONLY on send, so text typed here and
    // left unsent followed the user into the next conversation. Best case they
    // noticed; worst case they typed one more word and sent something meant
    // for one person to another. Staff who switch rooms all day are exactly
    // the people that bites.
    //
    // ⚠ Guarded on the token actually CHANGING. This handler re-fires on every
    // sidebar refresh and on re-selecting the room already open (see the
    // auto-join note in ServerCapabilities.h for the same hazard); without the
    // guard, a refresh landing between keystrokes would save a half-typed
    // draft and immediately restore it, fighting the cursor.
    //
    // Deliberately in-memory only. Persisting drafts would put unsent message
    // text into the registry, where it outlives the session and the user's
    // expectation of it — a privacy cost this defect does not require paying.
    if (m_composer && token != m_activeConvToken) {
        stashComposerDraftOnLeave();
        // Absent key yields an empty string, which clears the composer — the
        // behaviour a user expects when opening a room they have not drafted in.
        // take(), not value(): the draft now lives in the composer, and a copy
        // left in the map outlived the text once it was sent, blocking the
        // automatic install from every other room.
        m_composer->setText(talq::takeDraftOnEnter(m_composerDrafts, token));
    }

    if (token != m_activeConvToken) m_listByHand.reset();   // what was done by hand was for that chat
    // The open chat again, from one of its topics: that is its main chat, for the topic list and the message
    // field too. The messages alone changed, and the field still named the topic.
    else if (m_activeThreadId > 0) closeThread();
    m_activeConvToken = token;
    m_stripRefresh.start();     // which folder it is in
    // Transcribe: no control in a federated room (the file is on another server),
    // and the server's offer is checked at most once every 10 minutes from here.
    {
        Conversation room;
        m_chatPainter->setFederatedRoom(
            m_conversations->conversationForToken(token, &room) && room.isFederated);
        m_chatPainter->transcripts()->refreshAvailability(false);
    }

    // The call window and the main (chat/roster) window are independent —
    // navigating conversations here must NEVER move, dock, or otherwise
    // touch a live call window. (Previously this auto-docked an active call
    // to a corner PiP on every conversation navigation, including a
    // "reconnecting" blip re-selecting the SAME conversation, which yanked a
    // windowed call to the corner unexpectedly — e.g. mid-screen-share. The
    // call window still docks to PiP on its own via an explicit user
    // minimize, see CallWindow::changeEvent; that's a distinct,
    // user-initiated action and is unaffected by this.)

    // Switch from welcome to chat
    m_home->hide();
    m_header->show();
    m_chatPainter->show();
    m_composer->show();
    applyRoomGuards();
    if (m_updateBannerActive) {
        m_updateBanner->show();
        m_updateBanner->raise();
    }

    m_header->setConversationName(name);
    m_topicColumn->setChatName(name);
    m_header->setConversationUserId(userId);
    // Opening a chat should not wait for the next poll to learn whether this
    // colleague is working. observe() fetches immediately for an id it has
    // never seen, and is a no-op for one it already holds.
    if (m_shiftStatus && convType == 1 && !userId.isEmpty())
        m_shiftStatus->observe({userId});
    m_header->setConversationType(convType);
    m_header->setPeerStatus(userStatus, statusMessage, statusIcon);
    m_header->setActiveThreadId(0);
    m_header->setActiveThreadTitle("");
    m_header->setIsInTopicMode(false);
    m_isInTopicMode = false;

    // Show the topics panel for any real conversation (1:1, group,
    // public) once the server advertises threads support. Earlier
    // `>= 2` gate excluded 1:1 chats, but topics there are just a
    // sub-conversation between two people — same mechanism, same UX,
    // useful for separating distinct conversation threads with the
    // same contact. The panel hosts the "+ New topic" button — if we
    // wait for m_threads to signal hasTopicsChanged, empty rooms
    // never get it. (Applied at the end, by updateTopicMode.)
    const bool topicsVisible = (convType >= 1) && m_auth->hasThreadsSupport();

    // Without topics the first read takes the room to its last message, so its count goes at
    // once. With topics the read marker stops below what another topic has not shown yet: the
    // room keeps the server's count (the read's answer brings it), and a 0 here would come back
    // with the next list as a "new" count and raise a popup for messages already read.
    if (!topicsVisible)
        m_conversations->clearUnreadForToken(token);
    // joinRoom handles both REST (/participants/active) and signaling WebSocket.
    //
    // CALL GUARD (field 2026-07-03, Kalin↔a field tester "total regression"): the
    // signaling session can only be in ONE room, and a live call is BOUND to
    // its room + the Nextcloud session that joined it. Re-pointing the
    // signaling session at a different room here (or even re-joining the
    // SAME room, which mints a fresh Nextcloud session and retires the
    // in-call one) walks the user out of their own call — both sides
    // collapse to "Reconnecting" within seconds. So while a call is in
    // progress, chat navigation must NOT touch the signaling room at all:
    // chat history still loads via REST; only this room's live push hints
    // (typing, instant refresh) are deferred. The deferred room is joined
    // when the call ends (see the stateChanged handler in the constructor).
    if (m_callManager->state() != CallManager::Idle) {
        // A call is active — the signaling session stays pinned to the call
        // room, PERIOD. Never joinRoom here, not even for the call's OWN
        // conversation: we are already in that room, and a re-join mints a
        // fresh Nextcloud session that retires the in-call one (reachable even
        // for the call's own room during a WS reconnect blip, when the
        // client-side same-room guard is bypassed because m_authenticated is
        // momentarily false). Nothing to remember: the call-end handler
        // re-points signaling at whatever m_activeConvToken is then.
        qInfo() << "MainWindow: call in progress — signaling stays pinned to"
                << m_callManager->callToken() << "(viewing" << token << ")";
    } else {
        m_signaling->joinRoom(token);
    }
    m_threads->setConversationType(convType);
    // Polls are refused in one-to-one rooms, so the composer needs the type.
    if (m_composer) {
        m_composer->setConversationType(convType);
        m_composer->setParticipantType(m_conversations->participantTypeForToken(token));
    }
    m_threads->setConversationToken(token);

    m_messages->setThreadId(0);
    m_messages->setHideThreadMessages(false);
    m_messages->setConversationToken(token);

    m_header->setConversationToken(token);
    // Hand the sidebar's picture for this chat to the header, so it shows at once
    // (and is not downloaded twice). HERE, after the header's type, user id AND
    // token are set: the header files it under the key of what is open now, and a
    // group's key is its token.
    {
        const SidebarPainter::HeldAvatar held = m_sidebar->cachedAvatarFor(userId, token, convType);
        if (!held.image.isNull())
            m_header->setAvatarImage(held.image, held.fetchedMs);
    }
    m_header->setMessageCount(m_messages->rowCount());
    // Calls are offered only when the backend can carry one AND this user is
    // allowed to start one HERE. 0.65.3 gated the list action on canStartCall;
    // the header buttons need the same test or a restricted room still shows a
    // live call button that fails with a generic error. A call already running
    // here can always be joined (syncHeaderCallOffer).
    syncHeaderCallOffer();
    // Recording is moderator-only server-side; tell the call UI whether THIS
    // user may control it in THIS room so the button is simply absent rather
    // than present-and-403ing.
    {
        const int myType = m_conversations->participantTypeForToken(token);
        m_callManager->setCanControlRecording(myType == RoomParticipant::Owner
                                              || myType == RoomParticipant::Moderator
                                              || myType == RoomParticipant::GuestModerator);
    }
    m_header->setCallsUnavailableReason(m_callManager->callsUnavailableReason());

    // ── Talk 24 voice rooms: join the call on entering the room ──
    // "Voice rooms - Join call when joining conversation" (Talk 24
    // docs/constants.md:79). This is the whole point of a voice room: you open
    // it and you are in the call, no ringing, no join button.
    //
    // Every guard here matters, because auto-joining a call by mistake means a
    // HOT MIC in a room the user only meant to read:
    //   - gated on the presets capability, so a pre-24 server (where
    //     `attributes` is absent and parses as 0) can never trigger it;
    //   - never while already in a call, since joining a second one tears the
    //     first down;
    //   - once per token per session, because this function re-runs on every
    //     sidebar refresh and reselect — without the latch the user could
    //     hang up and be dragged straight back in on the next poll.
    // Audio-only (video=false): a voice room is by definition not a video call.
    if (talq::shouldAutoJoinCall(m_conversations->attributesForToken(token),
                                 m_auth && m_auth->supportsVoiceRooms(),
                                 !m_callManager->callToken().isEmpty(),
                                 m_autoJoinedVoiceRooms.contains(token))) {
        m_autoJoinedVoiceRooms.insert(token);
        qInfo() << "voice room" << token << "— auto-joining call (audio only)";
        m_callManager->setRemotePeerInfo(name, userId);
        m_callManager->startCall(token, /*video*/false);
    }

    updateTopicMode(topicsVisible);   // worked out above, before the unread count
}

void MainWindow::openThread(int threadId, const QString &title)
{
    m_activeThreadId = threadId;
    m_activeThreadTitle = talq::topicLabel(title);   // with its icon, or "#"
    m_header->setActiveThreadId(threadId);
    m_header->setActiveThreadTitle(m_activeThreadTitle);
    m_messages->setThreadId(threadId);
    m_composer->setTopicName(m_activeThreadTitle);
    // 0.40.9 — sync the topic-bar selection so the active topic chip is
    // visibly highlighted instead of "All messages" staying lit.
    if (m_topicTabBar) m_topicTabBar->setSelectedThreadId(threadId);
    m_topicColumn->setSelectedThreadId(threadId);
    m_topicPopup->setSelectedThreadId(threadId);
    // Tell the topic model which topic is open, so it counts that topic as
    // read. The chips come through here and never did, so the model only
    // learned of topics opened from the old side panel.
    if (m_threads) m_threads->selectTopic(threadId);
    pushTopicsToList();
}

// #182: a room clicked in the chat list whose unread messages are only in topics opens on the topic
// holding the oldest of them (core/TopicOpenPolicy.h has the rule and why). Decided ONCE, by the first
// scan of that room's topics after the click, and only while nothing the user did has picked a place:
// still that room, still in General, a composer with nothing in it (drafts are per room here, and
// openThread points the composer at the topic, so a half-typed line would go there), and soon enough
// after the click (kPullWindowMs). The topic opens the way a chip click opens it: its own view, held
// at its newest message by the room-open pin (ChatPainter::pinToBottom), with the "New messages" line
// above its first unread message; that line can be above the fold when the topic has many unread.
void MainWindow::maybeOpenUnreadTopic(const QString &token, bool scanOk)
{
    if (m_topicPullToken.isEmpty() || token != m_topicPullToken)
        return;
    const qint64 armedMs = m_topicPullArmedMs;
    m_topicPullToken.clear();   // once, whatever this answer says
    if (!scanOk || !m_threads || token != m_activeConvToken || !m_showTopics || m_activeThreadId != 0)
        return;
    if (!talq::topicopen::inTime(armedMs, QDateTime::currentMSecsSinceEpoch()))
        return;
    const bool composerIdle = m_composer
        && !talq::isUnsentText(m_composer->currentText())
        && !m_composer->isEditing() && !m_composer->hasStagedAttachment()
        && m_replyToId == 0 && m_editingMessageId == 0
        && !(m_recorder && m_recorder->isRecording());
    if (!composerIdle)
        return;
    const int threadId = m_threads->topicToOpenNow();
    if (threadId <= 0)
        return;
    // No room or topic name in the log: what someone reads is not for a log file.
    qInfo() << "topics: opening on the topic with the oldest unread message";
    openThread(threadId, m_threads->titleForThread(threadId));
}

// Talk keeps all of a person's devices quiet about a conversation while one of their sessions in it is
// "active", so that is only said while the chat is on the screen and somebody is there: TalQ in front (or
// left less than 10 s ago) and the computer used in the last 2 minutes (a lock counts as leaving). Never
// for a chat with topics: a message in another topic is not being read, and Talk cannot tell them apart.
void MainWindow::updateWatchedRoom()
{
    if (!m_signaling || !m_auth || !m_auth->hasCapability(QStringLiteral("session-state"))) return;
    bool front = QGuiApplication::applicationState() == Qt::ApplicationActive;
#ifdef Q_OS_WIN
    // Asked of Windows too: Qt can go on calling itself active while another app has the foreground.
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    front = front && pid == GetCurrentProcessId();
#endif
    if (front) m_awaySince.invalidate();
    else if (!m_awaySince.isValid()) m_awaySince.start();
    bool there = !m_awaySince.isValid() || m_awaySince.elapsed() < 10000;
#ifdef Q_OS_WIN
    LASTINPUTINFO used{};
    used.cbSize = sizeof(used);
    if (GetLastInputInfo(&used) && DWORD(GetTickCount() - used.dwTime) >= 120000) there = false;
#endif
    const bool read = there && m_chatPainter && m_chatPainter->isVisible()
        && m_threads && !m_threads->hasTopics();
    // Topics not known yet (a chat just opened), or being read again: as it was until they are.
    if (read && m_threads->isLoading()) return;
    m_signaling->setWatchedRoom(read ? m_activeConvToken : QString());
}

bool MainWindow::topicsInList() const
{
    return m_showTopics && m_threads && m_threads->hasTopics()
        && talq::topicview::viewFor(m_settings, m_activeConvToken) == talq::topicview::View::List;
}

void MainWindow::pushTopicsToList()
{
    QVector<SidebarPainter::SidebarTopic> rows;
    if (topicsInList() && !(m_topicColumn && m_topicColumn->isVisible())) {
        for (int i = 0; i < m_threads->rowCount(); ++i) {
            const QModelIndex x = m_threads->index(i);
            const bool main = x.data(ThreadListModel::IsAllMessagesRole).toBool();
            SidebarPainter::SidebarTopic t;
            t.id = main ? 0 : x.data(ThreadListModel::ThreadIdRole).toInt();
            t.title = main ? tr("Main chat") : x.data(ThreadListModel::TitleRole).toString();
            if (t.title.isEmpty()) t.title = tr("Thread %1").arg(t.id);
            t.unread = x.data(ThreadListModel::UnreadCountRole).toInt();
            t.muted = !main && x.data(ThreadListModel::NotificationLevelRole).toInt() == 3;
            rows.append(t);
        }
    }
    m_sidebar->setTopics(m_activeConvToken, rows, m_activeThreadId, m_auth && m_auth->hasThreadsSupport());
}

void MainWindow::closeThread()
{
    m_activeThreadId = 0;
    m_activeThreadTitle = "";
    m_header->setActiveThreadId(0);
    m_header->setActiveThreadTitle("");
    m_messages->setThreadId(0);
    m_composer->setTopicName("");
    if (m_topicTabBar) m_topicTabBar->setSelectedThreadId(0);
    m_topicColumn->setSelectedThreadId(0);
    m_topicPopup->setSelectedThreadId(0);
    if (m_threads) m_threads->selectTopic(0);
    pushTopicsToList();
}

void MainWindow::updateTopicMode(bool active)
{
    m_showTopics = active;
    m_isInTopicMode = active;
    m_header->setIsInTopicMode(active);
    m_messages->setHideThreadMessages(active);
    applyTopicView();

    if (active) {
        m_conversations->setHasTopics(m_activeConvToken, true);
    }
}

void MainWindow::closeOpenChat()
{
    if (m_sidebar) emit m_sidebar->homeRequested();
}

// The lights say who of the paired ERP's staff is on shift, by their name on the first account's server.
// The same name on another server is somebody else.
void MainWindow::applyShiftAccount()
{
    ShiftStatusService *shift = m_auth->slot().isEmpty() ? m_shiftStatus : nullptr;
    if (m_sidebar)    m_sidebar->setShiftStatus(shift);
    if (m_header)     m_header->setShiftStatus(shift);
    if (m_callWindow) m_callWindow->setShiftStatus(shift);
    if (m_personCard) m_personCard->setShiftStatus(shift);
}

// Another signed-in account into this window. What this one has unsent stays with it.
bool MainWindow::changeAccount(const QString &slot, const QString &openToken)
{
    if (slot == m_auth->slot()) {
        openConversation(openToken);
        return true;
    }
    if (m_auth->isChangingAccount() || m_auth->isRestoringSession()) return false;
    if (m_callManager->state() != CallManager::Idle) {
        showToastFor(tr("You are in a call. Change the account after it."), 4000);
        return false;
    }
    if (m_recorder && m_recorder->isRecording()) {
        showToastFor(tr("Finish the voice message first."), 4000);
        return false;
    }
    if (m_messages->hasQueuedUploads()) {
        showToastFor(tr("A file is still being sent. Change the account after it."), 4000);
        return false;
    }
    if (!m_answerAfterChange) {      // a call that was answered goes first
        for (QDialog *d : findChildren<QDialog *>(Qt::FindDirectChildrenOnly)) {
            if (d->isVisible() && (qobject_cast<PollComposerDialog *>(d) || qobject_cast<NewChatDialog *>(d))) {
                showToastFor(tr("Finish or close the open window first."), 4000);
                return false;
            }
        }
    }
    closeOpenChat();   // what is in the composer becomes the chat's draft
    if (!m_messages->parkOutbox()) {
        showToastFor(tr("Your unsent messages could not be saved, so the account was not changed."), 4000);
        return false;
    }
    const QString left = m_auth->slot();
    const QHash<QString, QString> drafts = m_composerDrafts;
    if (!drafts.isEmpty()) m_parkedDrafts.insert(left, drafts);
    m_openAfterChange = openToken;
    m_sidebar->keepRows();
    if (!m_auth->changeAccount(slot)) {
        m_parkedDrafts.remove(left);
        m_openAfterChange.clear();
        m_messages->restoreOutbox();
        return false;
    }
    return true;
}

void MainWindow::setBackgroundAccounts(BackgroundAccounts *accounts)
{
    m_otherAccounts = accounts;
    connect(accounts, &BackgroundAccounts::ringing, this, &MainWindow::ringFromOther);
    connect(accounts, &BackgroundAccounts::ringEnded, this, &MainWindow::endOtherRing);
    connect(accounts, &BackgroundAccounts::changed, this, &MainWindow::refreshAccounts);
    refreshAccounts();
}

// A call to an account that is not on screen. It rings like any other; Answer changes to the account and joins.
void MainWindow::ringFromOther(const QString &slot, const QString &account, const QString &token, const QString &name,
                               bool group, bool video)
{
    if (m_callManager->state() != CallManager::Idle) {
        m_notifications->notifyOtherAccount(name, tr("is calling you on %1").arg(account), QString());
        return;
    }
    m_otherRing = OtherRing{ slot, token };
    m_ringCard->ring(name, token, group, name, video, account);
    m_callManager->ringForOtherAccount(true);
    if (!isActiveWindow()) QApplication::alert(this);
}

// Right after a change of account the connection calls run over is still being made.
void MainWindow::joinWhenConnected(const QString &token, bool withVideo)
{
    const auto join = [this, token, withVideo, slot = m_auth->slot()]() {
        if (m_auth->slot() != slot || m_callManager->state() != CallManager::Idle) return;
        Conversation c;   // the call window says who it is
        if (m_conversations->conversationForToken(token, &c))
            m_callManager->setRemotePeerInfo(c.displayName, c.type == Conversation::OneToOne ? c.name : QString());
        m_callManager->startCall(token, withVideo, /*startMuted*/false, /*answering*/true);
    };
    if (m_signaling->isConnected()) {
        join();
        return;
    }
    auto *wait = new QTimer(this);
    wait->setSingleShot(true);
    connect(wait, &QTimer::timeout, this, [this, wait, slot = m_auth->slot()]() {
        wait->deleteLater();
        if (m_auth->slot() == slot) showToastFor(tr("The call could not be joined: no connection for calls yet."), 5000);
    });
    connect(m_signaling, &SignalingClient::connectedChanged, wait, [this, wait, join]() {
        if (!m_signaling->isConnected() || !wait->isActive()) return;
        wait->stop();
        wait->deleteLater();
        join();
    });
    wait->start(15'000);
}

void MainWindow::endOtherRing()
{
    if (!m_otherRing) return;
    m_otherRing.reset();
    m_callManager->ringForOtherAccount(false);
    followRing();
}

void MainWindow::addAccount()
{
    QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    if (talq::accounts::list(accounts).size() >= talq::accounts::kMax) {
        showToastFor(tr("TalQ holds up to %1 accounts.").arg(talq::accounts::kMax), 4000);
        return;
    }
    signInAccount(false);
}

// `again`: somebody who is in TalQ already and was refused; the new sign-in goes to the place they have.
void MainWindow::signInAccount(bool again)
{
    QString slot;                  // empty is a place too: the first account's
    bool any = false, known = false;
    {
        AddAccountDialog dlg(this);
        if (dlg.exec() == QDialog::Accepted) {
            any = true;
            slot = dlg.slot();
            known = dlg.wasKnown();
        }
    }
    QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    if (any && !known && talq::accounts::list(accounts).size() > talq::accounts::kMax) {
        m_auth->removeAccount(slot);         // signed in as somebody else, with every place taken
        showToastFor(tr("TalQ holds up to %1 accounts.").arg(talq::accounts::kMax), 4000);
        any = false;
    }
    if (known && !again) showToastFor(tr("That account is in TalQ already."), 4000);
    if (any && changeAccount(slot)) return;
    // Not on screen (a call, or it was given up): what runs in the background is brought up to date.
    if (!m_otherAccounts) return;
    if (known) m_otherAccounts->restart(slot);
    else       m_otherAccounts->sync();
    refreshAccounts();
}

bool MainWindow::pickAccount(const QString &slot)
{
    if (m_otherAccounts && m_otherAccounts->needsSignIn(slot)) {
        QTimer::singleShot(0, this, [this, slot]() { offerSignInAgain(slot); });
        return false;
    }
    if (slot != m_auth->slot())
        return changeAccount(slot);
    if (!m_auth->isLoggedIn() && !m_auth->isRestoringSession())
        m_auth->tryRestore();       // from the sign-in page: its server did not answer before
    return true;
}

void MainWindow::offerSignInAgain(const QString &slot)
{
    QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    const QVector<talq::accounts::Account> all = talq::accounts::list(accounts);
    const auto it = std::find_if(all.cbegin(), all.cend(), [&](const auto &a) { return a.slot == slot; });
    if (it == all.cend()) return;
    QMessageBox ask(QMessageBox::Question, tr("Accounts"),
                    tr("%1 no longer accepts the sign-in of %2.").arg(talq::accounts::title(*it, all), talq::accounts::person(*it)),
                    QMessageBox::Cancel, this);
    ask.setTextFormat(Qt::PlainText);
    ask.setInformativeText(tr("Sign in again, or remove the account from this computer. Removing it deletes its "
                              "unsent messages here; nothing on the server changes."));
    auto *again = ask.addButton(tr("Sign in again"), QMessageBox::AcceptRole);
    auto *remove = ask.addButton(tr("Remove"), QMessageBox::DestructiveRole);
    ask.setDefaultButton(again);
    ask.exec();
    if (ask.clickedButton() == again) {
        signInAccount(true);
    } else if (ask.clickedButton() == remove && slot != m_auth->slot()) {
        m_auth->removeAccount(slot);
        m_parkedDrafts.remove(slot);
        m_ownPictures.remove(slot);
        if (m_otherAccounts) m_otherAccounts->sync();
        refreshAccounts();
    }
}

// What is open over the window belongs to the account that is leaving: its chat, its server.
void MainWindow::closeAccountDialogs()
{
    for (QDialog *d : findChildren<QDialog *>(Qt::FindDirectChildrenOnly)) {
        if (d->isVisible() && d != m_settingsDialog && d != m_statusPopover) d->reject();
    }
    if (m_imageViewer) m_imageViewer->close();
}

void MainWindow::showAccountsMenu(const QPoint &globalPos)
{
    QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    const QVector<talq::accounts::Account> all = talq::accounts::list(accounts);
    const PainterTheme theme(m_themeId);
    QMenu menu(this);
    menu.setStyleSheet(QStringLiteral("QMenu{icon-size:32px;}"));
    const auto plain = [](QString s) { return s.simplified().replace(QLatin1Char('&'), QLatin1String("&&")); };
    for (int i = 0; i < all.size(); ++i) {
        const talq::accounts::Account &a = all[i];
        AccountStrip::Item item{ a.slot, talq::accounts::letters(a, all), {}, 0, false, a.slot == m_auth->slot() };
        QString label = plain(talq::accounts::title(a, all)) + QStringLiteral("  \u00B7  ") + plain(talq::accounts::person(a));
        if (m_otherAccounts && m_otherAccounts->needsSignIn(a.slot))
            label += QLatin1Char('\t') + tr("sign in again");
        else if (const int unread = m_otherAccounts ? m_otherAccounts->unreadOf(a.slot) : 0; unread > 0)
            label += QLatin1Char('\t') + (unread > 99 ? QStringLiteral("99+") : QString::number(unread));
        QAction *act = menu.addAction(QIcon(AccountStrip::mark(item, i, theme, 32, devicePixelRatioF())), label);
        if (item.shown) {
            QFont bold = act->font();
            bold.setWeight(QFont::DemiBold);
            act->setFont(bold);
        }
        connect(act, &QAction::triggered, this, [this, slot = a.slot]() { pickAccount(slot); });
    }
    if (!all.isEmpty()) menu.addSeparator();
    if (m_chatMode) {
        // The picture is where the status was; in a menu of accounts it has to stay in reach.
        if (accountsInMenu()) connect(menu.addAction(tr("Set your status…")), &QAction::triggered, this,
                                      &MainWindow::openStatusPopover, Qt::QueuedConnection);
        using talq::accounts::View;
        const View now = talq::accounts::view(m_settings);
        const auto offer = [&](View v, const QString &text) {
            if (all.size() > 1 && now != v)
                connect(menu.addAction(text), &QAction::triggered, this, [this, v]() { setAccountView(v); });
        };
        offer(View::Column, tr("Show the accounts in a column"));
        if (!accountsInMenu()) offer(View::Menu, tr("Show the accounts in a menu on your picture"));
        offer(View::List, tr("Show all chats in one list"));
    }
    QAction *add = menu.addAction(tr("Add an account…"));
    add->setEnabled(all.size() < talq::accounts::kMax);
    // After the menu has closed: the sign-in is a window of its own.
    connect(add, &QAction::triggered, this, &MainWindow::addAccount, Qt::QueuedConnection);
    menu.exec(globalPos);
}

bool MainWindow::accountsInMenu() const
{
    return m_accountCount > 1 && m_accountStrip->isHidden()
        && talq::accounts::view(m_settings) != talq::accounts::View::List;
}

void MainWindow::showTogether(bool all)
{
    if (m_settings.value(talq::accounts::togetherKey(), true).toBool() == all) return;
    m_settings.setValue(talq::accounts::togetherKey(), all);
    refreshAccounts();
}

void MainWindow::applyTogether()
{
    const bool list = m_accountCount > 1 && talq::accounts::view(m_settings) == talq::accounts::View::List;
    m_accountTabs->setVisible(list && !m_listAsRail && !callsShown());
    const bool all = list && m_settings.value(talq::accounts::togetherKey(), true).toBool();
    QVector<SidebarPainter::OtherAccount> others;
    QString ownName;
    QColor ownHue;
    if (all && m_otherAccounts) {
        const QSettings kept(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
        const QVector<talq::accounts::Account> accounts = talq::accounts::list(kept);
        for (int i = 0; i < accounts.size(); ++i) {
            const talq::accounts::Account &a = accounts[i];
            const QString name = talq::accounts::tagName(a, accounts);
            if (a.slot == m_auth->slot()) {
                ownName = name;
                ownHue = AccountStrip::hue(i);
            } else {
                others.append({ a.slot, name, AccountStrip::hue(i), m_otherAccounts->chatsOf(a.slot), m_otherAccounts->apiOf(a.slot) });
            }
        }
    }
    const bool before = m_sidebar->together();
    m_sidebar->setAccounts(all, ownName, ownHue, others);
    if (before != m_sidebar->together()) refreshFolderStrip();   // folders are one account's: none beside the one list
}

void MainWindow::setAccountView(talq::accounts::View view)
{
    m_settings.setValue(talq::accounts::viewKey(), talq::accounts::id(view));
    placeAccounts();
    noteSettingsChange("account_view");
    if (m_settingsDialog) m_settingsDialog->reloadSyncedSettings();
}

void MainWindow::refreshAccounts()
{
    if (!m_accountStrip) return;
    QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    const QVector<talq::accounts::Account> all = talq::accounts::list(accounts);
    m_accountCount = int(all.size());
    QVector<AccountStrip::Item> items;
    for (const talq::accounts::Account &a : all) {
        AccountStrip::Item it{ a.slot, talq::accounts::letters(a, all), {}, 0, false, a.slot == m_auth->slot() };
        it.tip = talq::accounts::title(a, all) + QLatin1Char('\n') + talq::accounts::person(a);
        if (talq::accounts::title(a, all) != talq::accounts::host(a))
            it.tip += QStringLiteral("  \u00B7  ") + talq::accounts::host(a);
        if (m_otherAccounts) {
            it.unread = m_otherAccounts->unreadOf(a.slot);
            it.refused = m_otherAccounts->needsSignIn(a.slot);
            if (it.refused) it.tip += QLatin1Char('\n') + tr("Has to sign in again");
        }
        items.append(it);
    }
    m_accountStrip->setItems(items, all.size() < talq::accounts::kMax);
    QVector<AccountTabs::Item> tabs;
    for (int i = 0; i < items.size(); ++i) {
        AccountTabs::Item tab{ items[i], talq::accounts::tagName(all[i], all) };
        if (tab.account.shown) tab.account.unread = m_conversations->totalUnread();
        tabs.append(tab);
    }
    m_accountTabs->setItems(tabs, m_settings.value(talq::accounts::togetherKey(), true).toBool());
    placeAccounts();
}

void MainWindow::placeAccounts()
{
    if (!m_accountStrip || !m_splitter) return;
    const bool fits = m_chatPage->width() - AccountStrip::kWidth
        >= talq::topicview::kListMin + talq::topicview::kChatMin;
    const bool column = m_accountCount > 1 && fits
        && talq::accounts::view(m_settings) == talq::accounts::View::Column;
    if (column == m_accountStrip->isHidden()) {
        m_accountStrip->setVisible(column);
        // The list and the folders lie over the splitter by its place in the window, which has just moved.
        m_chatPage->layout()->activate();
        placeSidebar();
        QTimer::singleShot(0, this, &MainWindow::applyTopicView);
    }
    m_otherDot->setVisible(accountsInMenu() && m_otherAccounts && m_otherAccounts->totalUnread() > 0);
    applyTogether();
}

// At once, before the server has answered: from what was saved at the last sign-in.
void MainWindow::showAccountIdentity()
{
    QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
    const talq::accounts::Account a = talq::accounts::read(accounts, m_auth->slot());
    m_profileNameLabel->setText(talq::accounts::person(a));
    const QPixmap picture = m_ownPictures.value(a.slot);
    if (!picture.isNull()) {
        m_profileAvatarLabel->setPixmap(picture);
        m_profileAvatarLabel->setStyleSheet(QString());
    } else {
        m_profileAvatarLabel->clear();
        m_profileAvatarLabel->setStyleSheet(QStringLiteral("border-radius:18px;background:%1;")
            .arg(PainterTheme(m_themeId).accentText.name(QColor::HexRgb)));
    }
}

void MainWindow::switchToChat()
{
    const bool here = m_chatMode && m_stack->currentWidget() == m_chatPage;   // another account, same window
    m_chatMode = true;
    m_stack->setCurrentWidget(m_chatPage);
    if (!here) restoreChatGeometry();
    QTimer::singleShot(0, this, [this]() {   // the window has its size now
        placeAccounts();
        applyTopicView();
    });
    m_conversations->refresh();

    // Show the Mission Control home (rebuilds only if a theme change happened
    // while it was hidden) and populate telemetry.
    showWelcome();
    m_chatPainter->hide();
    m_composer->hide();
}


void MainWindow::showReleaseNotes(const QString &markdown)
{
    PainterTheme t(m_themeId, m_fontScale);
    auto hx = [](const QColor &c){ return c.name(QColor::HexRgb); };

    auto *dlg = new QDialog(this);
    dlg->setWindowTitle(tr("What's new"));
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->resize(640, 560);
    dlg->setStyleSheet(QString(
        "QDialog{background:%1;}"
        "QPushButton{background:%2;color:%3;border:none;border-radius:8px;"
        "padding:8px 18px;font-size:13px;font-weight:600;}"
        "QPushButton:hover{background:%4;}")
        .arg(hx(t.bgPrimary), hx(t.bgSurface), hx(t.textPrimary),
             hx(t.bgSecondary)));

    auto *lay = new QVBoxLayout(dlg);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);

    auto *hdr = new QLabel(tr("What's new"), dlg);
    hdr->setStyleSheet(QString(
        "color:%1;font-size:17px;font-weight:600;"
        "padding:16px 26px;border-bottom:1px solid %2;background:%3;")
        .arg(hx(t.textPrimary), hx(t.divider), hx(t.bgSurface)));
    lay->addWidget(hdr);

    auto *tb = new QTextBrowser(dlg);
    tb->setFrameShape(QFrame::NoFrame);
    tb->setOpenExternalLinks(true);
    tb->setStyleSheet(QString(
        "QTextBrowser{background:%1;color:%2;border:none;"
        "padding:6px 26px 24px;font-size:13px;}")
        .arg(hx(t.bgPrimary), hx(t.textPrimary)));
    // Markdown -> QTextDocument uses minimal default CSS (cramped headings,
    // no theme color). A document style sheet, set BEFORE setMarkdown,
    // gives the release notes real hierarchy and on-theme colors.
    tb->document()->setDefaultStyleSheet(QString(
        "h1{font-size:21px;font-weight:700;color:%1;margin:18px 0 8px;}"
        "h2{font-size:17px;font-weight:700;color:%1;margin:22px 0 8px;}"
        "h3{font-size:13px;font-weight:700;color:%2;margin:16px 0 4px;}"
        "p{color:%1;margin:7px 0;}"
        "li{color:%1;margin:5px 0;}"
        "strong,b{color:%3;font-weight:700;}"
        "code{color:%3;}"
        "a{color:%3;text-decoration:none;}")
        .arg(hx(t.textPrimary), hx(t.textSecondary), hx(t.accentText)));
    tb->setMarkdown(markdown);
    tb->setReadOnly(true);
    lay->addWidget(tb, 1);

    auto *footer = new QHBoxLayout();
    footer->setContentsMargins(26, 14, 26, 18);
    footer->addStretch();
    auto *closeBtn = new QPushButton(tr("Close"), dlg);
    closeBtn->setCursor(Qt::PointingHandCursor);
    connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::accept);
    footer->addWidget(closeBtn);
    lay->addLayout(footer);

    dlg->show();
}

void MainWindow::setEntryController(EntryController *entries)
{
    // Called once, from main(), right after the window is built.
    m_entries = entries;
    if (entries)
        connect(entries, &EntryController::statusChanged, this, &MainWindow::refreshHome);
    if (m_settingsDialog)
        m_settingsDialog->setEntryController(entries);
    refreshHome();
}

// What home says about the things TalQ stands on, in words for the person at the desk; the technical facts are one
// click away. Called when home is shown and whenever a connection changes.
void MainWindow::refreshHome()
{
    if (!m_home || !m_home->isVisible()) return;
    using Scene = talq::HomeScene;
    using State = Scene::State;
    QVector<Scene::PlanetInfo> planets(Scene::PlanetCount);

    // While the account is being changed nothing is wrong yet: the next one is on its way.
    const bool coming = m_auth && (m_auth->isChangingAccount() || m_auth->isRestoringSession());
    const QString person = m_auth && m_auth->displayName().isEmpty() && coming ? m_profileNameLabel->text()
                         : m_auth ? m_auth->displayName() : QString();
    m_home->setGreeting(person.section(QLatin1Char(' '), 0, 0));

    QString url = m_auth ? m_auth->serverUrl() : QString();
    url.remove(QRegularExpression(QStringLiteral("^https?://")));
    const bool serverOn = !url.isEmpty() && (!m_api || m_api->isServerReachable());
    auto &server = planets[Scene::Server];
    server.name = tr("Server");
    server.word = coming ? tr("Connecting") : serverOn ? tr("Connected") : tr("No answer");
    server.meaning = coming || serverOn ? tr("Your messages and chats come from here")
                                        : tr("The server does not answer. TalQ keeps trying");
    server.state = coming ? State::Connecting : serverOn ? State::Well : State::Trouble;
    server.help = tr("Check that this computer is online. If other pages open, the server itself may be down.");
    if (!serverOn && !coming) server.action = tr("Try again");
    server.facts = { { tr("Address"), url } };
    if (m_auth) {
        server.facts.append({ QStringLiteral("Nextcloud"), m_auth->nextcloudVersion() });
        server.facts.append({ QStringLiteral("Talk"), m_auth->talkVersion() });
    }
    // Diagnostics of an account with several ways in: each with its last check.
    if (m_entries)
        for (const QString &line : m_entries->statusLines()) server.facts.append({ tr("Route"), line });

    // The media pieces calls are made of; one that is missing is why a call fails.
    QStringList missing;
    for (const char *name : { "webrtc", "opus", "vpx", "srtp", "dtls", "nice", "wasapi2" }) {
        if (GstPlugin *plugin = gst_registry_find_plugin(gst_registry_get(), name)) gst_object_unref(plugin);
        else missing << QString::fromLatin1(name);
    }
    const bool callsOn = m_signaling && m_signaling->isConnected();
    // Something that has only just gone is connecting, not in trouble: at the start, after signing in, in a short gap.
    const auto downFor = [this](QElapsedTimer &since, bool up) {
        constexpr int kPatience = 20'000;
        if (up) { since.invalidate(); return false; }
        if (!since.isValid()) {
            since.start();
            QTimer::singleShot(kPatience + 300, this, &MainWindow::refreshHome);
        }
        return since.elapsed() >= kPatience;
    };
    const bool callsGone = downFor(m_homeCallsDown, callsOn);
    auto &calls = planets[Scene::Calls];
    calls.name = tr("Calls");
    calls.word = !missing.isEmpty() ? tr("Incomplete") : callsOn ? tr("Ready") : callsGone ? tr("Not ready") : tr("Connecting");
    calls.meaning = !missing.isEmpty() ? tr("Parts for calls are missing. Install TalQ again")
                  : callsOn ? tr("You can call and be called")
                            : tr("Calls cannot start right now. TalQ is connecting");
    calls.state = !missing.isEmpty() || callsGone ? State::Trouble : callsOn ? State::Well : State::Connecting;
    calls.help = tr("If this lasts, restart TalQ, or tell whoever looks after your server.");
    if (m_callManager && callsOn) {
        if (const QString host = m_callManager->selectedSignalingLabel(); !host.isEmpty())
            calls.facts.append({ tr("Connected through"), host });
        if (const int ms = m_callManager->selectedSignalingRttMs(); ms >= 0)
            calls.facts.append({ tr("Delay"), tr("%1 ms").arg(ms) });
    }
    if (!missing.isEmpty()) calls.facts.append({ tr("Missing"), missing.join(QStringLiteral(", ")) });

    const bool pushOn = m_push && m_push->isConnected();
    const bool newsGone = downFor(m_homePushDown, pushOn);
    auto &news = planets[Scene::Notifications];
    news.name = tr("Notifications");
    news.word = pushOn ? tr("Instant") : newsGone ? tr("A little later") : tr("Connecting");
    news.meaning = pushOn ? tr("New messages arrive the moment they are sent")
                          : tr("New messages may arrive a little later than usual");
    news.state = pushOn ? State::Well : newsGone ? State::Trouble : State::Connecting;
    news.help = tr("Nothing is lost. If this lasts, tell whoever looks after your server.");
    if (!pushOn && serverOn && m_auth && !m_auth->capabilities().hasNotifyPush()) {
        // This server has no service for it: nothing is broken, TalQ asks by itself.
        news.word = tr("On");
        news.meaning = tr("TalQ asks the server for new messages every few seconds");
        news.state = State::Well;
    }
    if (m_notifications && !m_notifications->isNotificationsEnabled()) {
        news.word = tr("Off");
        news.meaning = tr("You have turned notifications off. New messages still arrive");
        news.state = State::Off;
        news.action = tr("Settings");
    }
    news.facts = { { tr("How"), pushOn ? tr("Live connection") : tr("TalQ asks the server now and then") } };

    const QString accel = m_callManager ? m_callManager->gpuAccelStatus() : tr("Software only");
    const bool accelerated = accel != QLatin1String("Software only");
    const talq::EncodeTierCap cap = talq::encodeTierCap(m_callManager ? m_callManager->gpuClass() : talq::GpuClass::Software);
    auto &video = planets[Scene::Video];
    video.name = tr("Video");
    video.word = accelerated ? tr("Fast") : tr("Basic");
    video.meaning = accelerated ? tr("The graphics card helps with video, so the computer stays quick in calls")
                                : tr("The processor does the video work. Calls work, but the computer has more to do");
    video.state = accelerated ? State::Well : State::Off;
    if (const QStringList cards = talq::gpuAdapterNames(); !cards.isEmpty())
        video.facts.append({ tr("Graphics"), cards.join(QStringLiteral(" + ")) });
    video.facts.append({ tr("Method"), accel });
    if (cap.maxSendHeight > 0) {
        video.facts.append({ tr("Your camera"), tr("up to %1p").arg(cap.maxSendHeight) });
        if (!cap.homeText.isEmpty()) video.facts.append({ tr("Why"), cap.homeText });
    }

    auto &fifth = planets[Scene::Fifth];
    if (!CtiService::serverUrl().isEmpty()) {
        // The desk phone. Linked but not connected looks like working until somebody rings, so that is trouble.
        const bool linked = !CtiService::token().isEmpty();
        const bool on = m_cti && m_cti->isConnected();
        const bool phoneGone = downFor(m_homePhoneDown, on || !linked);
        const QString ext = m_cti ? m_cti->extension() : QString();
        fifth.name = tr("Desk phone");
        fifth.word = !linked ? tr("Not linked") : on ? (ext.isEmpty() ? tr("Linked") : tr("Extension %1").arg(ext)) : tr("Connecting");
        fifth.meaning = !linked ? tr("Link your desk phone, and a card shows who is calling while it rings")
                      : on ? tr("When it rings, a card shows who is calling")
                           : tr("Your desk phone is not connected, so no card shows who is calling");
        fifth.state = !linked ? State::Off : phoneGone ? State::Trouble : on ? State::Well : State::Connecting;
        fifth.help = tr("If this lasts, link the phone again in Settings.");
        fifth.action = linked ? tr("Settings") : tr("Set up");
    } else {
        fifth.name = tr("Version");
        fifth.word = QApplication::applicationVersion();
        fifth.meaning = m_updateBannerActive ? tr("A newer version is ready to install") : tr("The TalQ you are using");
        fifth.action = tr("What's new");
    }
    m_home->setPlanets(planets);
    refreshHomeChats();
}

// The chats with something unread, newest first; the archived ones stay out, as in the list.
void MainWindow::refreshHomeChats()
{
    if (!m_home || !m_home->isVisible()) return;
    using Model = ConversationListModel;
    QVector<QPair<qint64, talq::HomeScene::Waiting>> found;
    for (int i = 0; i < m_conversations->rowCount(); ++i) {
        const QModelIndex x = m_conversations->index(i, 0);
        const int count = x.data(Model::UnreadCountRole).toInt();
        const bool mention = x.data(Model::UnreadMentionRole).toBool();
        if ((count <= 0 && !mention) || x.data(Model::ArchivedRole).toBool()) continue;
        talq::HomeScene::Waiting w;
        w.token = x.data(Model::TokenRole).toString();
        w.title = x.data(Model::DisplayNameRole).toString();
        w.preview = PainterTheme::formatPreviewText(x.data(Model::LastAuthorRole).toString(), x.data(Model::LastMessageRole).toString());
        const qint64 when = x.data(Model::LastActivityRole).toLongLong();
        w.time = PainterTheme::formatRelativeTime(when);
        w.count = qMax(1, count);
        w.mention = mention;
        w.group = talq::isGroupConversation(x.data(Model::TypeRole).toInt());
        found.append({ when, w });
    }
    std::stable_sort(found.begin(), found.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    QVector<talq::HomeScene::Waiting> chats;
    for (const auto &f : found) chats << f.second;
    m_home->setWaiting(chats, (m_homeListKnown && m_conversations->loadedOnce()) || m_conversations->rowCount() > 0);
}

// React to the REST layer's reachability verdict the common chat-app way: just show or
// hide the quiet "Connecting…" strip and refresh the Home tile. Intentionally
// NO desktop/OS notification — chat apps don't toast you for a transient
// connection blip — and nothing here disables any widget, so the cached chat
// list and history stay fully usable while offline.
void MainWindow::onServerReachabilityChanged(bool online)
{
    if (online) {
        m_offlineAnimTimer.stop();
        if (m_offlineBanner) m_offlineBanner->hide();
        // The server is answering again: an unsent message may go now. A hint,
        // not a trigger -- it only pulls the outbox's next check forward (this
        // edge needs two misses to flip and never fires for a lone timeout or an
        // HTTP error, so the outbox also runs on its own backoff).
        if (m_messages) m_messages->kickOutbox();
        // Folder sync's reachability edge (D18): this is the true edge (ApiClient
        // emits only on a change). The controller retries a waiting cycle or a
        // pending push, and does nothing otherwise.
        if (m_folderSync
            && talq::folderSyncHookDue(talq::FolderSyncWindowEvent::ReachabilityRestored, false,
                                       folderSyncQuitting()))
            m_folderSync->onReachabilityRestored();
        // Settings sync's own edge: a waiting cycle or a pending change, judged there.
        // Gated on a CERTAIN quit only, as checkSettingsSyncFront is: m_folderSyncQuitting
        // (inside folderSyncQuitting()) is also set by a main-window close the call window
        // outlives and by a cancelled Windows shutdown, and stays set until the main window
        // is back, so gating on it would drop this retry and leave the cycle on its backoff.
        if (m_settingsSync && !m_folderSyncStopped
            && !talq::g_shutdownWatchdogArmed.load(std::memory_order_relaxed))
            m_settingsSync->onReachabilityRestored();
    } else {
        m_offlineDots = 0;
        if (m_offlineLabel) m_offlineLabel->setText(tr("Connecting…"));
        if (m_offlineBanner) {
            m_offlineBanner->show();
            m_offlineBanner->raise();   // keep above sibling painter widgets
        }
        if (!m_offlineAnimTimer.isActive()) m_offlineAnimTimer.start();
    }

    refreshHome();   // update the Home "server" tile + status pill
    refreshConnectionHealth();
}

// Which fault, if any, the chat-column health strip is currently reporting.
//
// The ordering is deliberate: a TERMINAL refusal outranks an unreachable
// service, because it is a verdict the server has already given us and no
// amount of waiting changes it. Everything else has to outlive a threshold
// first -- the app must not shout about a two-second blip, and the existing
// offline strip already covers ordinary transience in a calmer voice.
void MainWindow::refreshConnectionHealth()
{
    if (!m_healthBanner || !m_healthLabel)
        return;

    // connectedChanged gives the edge; this clock gives the AGE, which is what
    // separates "reconnecting" from "this has been broken since breakfast".
    const bool sigUp = m_signaling && m_signaling->isConnected();
    if (sigUp)
        m_sigDownSince.invalidate();
    else if (!m_sigDownSince.isValid())
        m_sigDownSince.start();

    // How long ordinary web access has been up. Restarted from zero on every
    // outage, so the threshold below measures time since the NETWORK returned
    // rather than time since the fault began -- a laptop that spent the night
    // shut has hours on its fault clocks and would otherwise accuse the
    // firewall the instant it woke.
    const bool srvUp = !m_api || m_api->isServerReachable();
    if (!srvUp)
        m_onlineSince.invalidate();
    else if (!m_onlineSince.isValid())
        m_onlineSince.start();

    const CtiClient::Health h = m_cti ? m_cti->health() : CtiClient::Health::Off;

    talq::ConnectionHealthInputs in;
    in.ctiInUse                 = (h != CtiClient::Health::Off);
    in.ctiConnected             = (h == CtiClient::Health::Connected);
    in.ctiEverConnected         = m_cti && m_cti->everConnected();
    in.ctiRefusedNoExtension    = (h == CtiClient::Health::RefusedNoExtension);
    in.ctiRefusedUnauthorised   = (h == CtiClient::Health::RefusedUnauthorised);
    in.erpRefused               = ShiftStatusService::keyRefused();
    in.ctiUnhealthyMs           = m_cti ? m_cti->unhealthyForMs() : 0;
    in.signalingUp              = sigUp;
    in.signalingDownMs          = m_sigDownSince.isValid() ? m_sigDownSince.elapsed() : 0;
    in.serverReachable          = srvUp;
    in.serverReachableForMs     = m_onlineSince.isValid() ? m_onlineSince.elapsed() : 0;

    // The second witness. Push is a DIFFERENT service on a different URL, so
    // signalling and push both dead while ordinary HTTP to the same server is
    // healthy points at this machine's ability to hold a live connection at
    // all -- not at either server. See ConnectionHealthPolicy.h.
    const bool pushUp = !m_push || m_push->isConnected();
    if (pushUp)
        m_pushDownSince.invalidate();
    else if (!m_pushDownSince.isValid())
        m_pushDownSince.start();
    in.pushUp                   = pushUp;
    in.pushDownMs               = m_pushDownSince.isValid() ? m_pushDownSince.elapsed() : 0;
    in.proxyAuthFailed          = talq::proxyAuthenticationFailed();

    // Nothing is expected to be up until the user is actually logged in and the
    // background services have been told the server's URLs. Before that every
    // socket is legitimately down while ApiClient still reports "reachable"
    // (it assumes reachable until something proves otherwise), which is exactly
    // the shape of a fault -- and a fresh install sitting on the login screen
    // would accuse the user's IT department two minutes after first launch.
    in.servicesExpected         = m_auth && m_auth->isLoggedIn();

    // Whether the SERVER offers each service. Not "has it ever connected":
    // a proxy-blocked machine learns both URLs over plain HTTP and then fails
    // to connect, which is a fault; a stock Nextcloud with neither service is
    // simply a smaller deployment and must never be warned about.
    in.signalingConfigured      = m_signaling && !m_signaling->signalingUrl().isEmpty();
    in.pushConfigured           = m_push && m_push->isConfigured();
    in.serverHttpHealthy        = !m_api || m_api->isServerHealthy();

    const talq::HealthFault fault = talq::decideHealthFault(in);
    const QString key = QString::fromLatin1(talq::healthFaultKey(fault));
    const bool showAction = talq::healthFaultHasAction(fault);

    // A verdict the server has already given, rather than something still in
    // flight. These skip the escalation clocks entirely -- there is nothing to
    // wait for, so holding the warning back only delays the fix.
    const bool terminal = (fault == talq::HealthFault::CtiNoExtension
                        || fault == talq::HealthFault::CtiUnauthorised
                        || fault == talq::HealthFault::ProxyAuthRequired);

    QString text;         // the banner and the notification body
    QString shortReason;  // the tray tooltip: a few words, read on hover
    switch (fault) {
    case talq::HealthFault::None:
        break;
    case talq::HealthFault::CtiNoExtension:
        text = tr("No phone extension is linked to your account, so you will not see "
                  "who is calling. Ask an administrator to link one — pairing this "
                  "computer again will not fix it.");
        shortReason = tr("no extension linked");
        break;
    case talq::HealthFault::CtiUnauthorised:
        text = tr("This computer is no longer authorised, so you will not see who is "
                  "calling or who is on shift. Pair it again in Settings.");
        shortReason = tr("not authorised, pair again");
        break;
    case talq::HealthFault::ProxyAuthRequired:
        text = tr("Your network's proxy is asking TalQ for a username and password, "
                  "which TalQ cannot provide. Messages may still work, but calls and "
                  "call pop-ups will not. Ask your IT admin to let this computer reach "
                  "TalQ's servers without signing in to the proxy.");
        shortReason = tr("proxy needs a sign-in");
        break;
    case talq::HealthFault::WebSocketsBlocked:
        // The finding that took a week to reach by hand. Say what was actually
        // observed -- ordinary web access works, live connections do not -- so
        // an IT admin reading it over the user's shoulder knows where to look
        // instead of testing whether the site loads, which it does.
        text = tr("TalQ can load your messages but cannot hold a live connection, so "
                  "calls, instant message alerts and call pop-ups will not work. This "
                  "is usually a firewall or proxy that allows ordinary web pages but "
                  "blocks live connections; it can also mean the server is having "
                  "trouble. If it does not clear on its own, contact your IT admin.");
        shortReason = tr("live connections blocked");
        break;
    case talq::HealthFault::SignalingDown:
        text = tr("TalQ cannot reach the call server, so calls may not connect. If this "
                  "does not clear on its own, a firewall or group policy may be blocking "
                  "it — contact your IT admin.");
        shortReason = tr("call server unreachable");
        break;
    case talq::HealthFault::CtiNeverConnected:
        text = tr("TalQ has not been able to reach the call service, so you will not see "
                  "who is calling. This usually means a firewall or group policy is "
                  "blocking it — contact your IT admin.");
        shortReason = tr("phone system unreachable");
        break;
    case talq::HealthFault::CtiLost:
        text = tr("TalQ has lost the call service, so you will not see who is calling. "
                  "It is still trying to reconnect.");
        shortReason = tr("phone system lost");
        break;
    }

    // ---- escalation -------------------------------------------------------
    //
    // How LOUD, decided separately from WHAT, in AlertEscalationPolicy.h. The
    // split matters: this is the code path that was withdrawn once already for
    // being too noisy, and the rules that keep it honest belong somewhere they
    // can be tested rather than inline in a widget refresh.
    //
    // Two continuities are tracked here rather than in the policy, because they
    // are about the SEQUENCE of refreshes and the policy only sees one moment:
    //
    //  * The fault clock runs on "is anything wrong", NOT on which fault is
    //    named. Faults are ranked, so a machine that gets WORSE can change its
    //    label -- CTI lost for ten minutes, then signalling drops too and
    //    outranks it. Restarting the clock there would put the tray disc OUT at
    //    the exact moment the situation deteriorated, and hold it out for
    //    another five minutes.
    //
    //  * Which faults have been notified is remembered ACROSS brief recoveries.
    //    A standing fault behind a flaky link clears and returns every time the
    //    Wi-Fi roams; forgetting on the first healthy poll would re-toast the
    //    same unchanged problem every few minutes, which is precisely the
    //    behaviour that got the old notifications removed.
    const bool faultPresent = !key.isEmpty();

    if (faultPresent) {
        m_healthySince.invalidate();
        if (!m_healthFaultSince.isValid())
            m_healthFaultSince.start();
    } else {
        m_healthFaultSince.invalidate();
        if (!m_healthySince.isValid())
            m_healthySince.start();
        // Only once the machine has been genuinely well for a while do we
        // forget what we already said. Long enough that a roam or a lid does
        // not reset it; short enough that a problem returning tomorrow is
        // treated as news.
        constexpr qint64 kForgetAfterMs = 300000;
        if (m_healthySince.elapsed() > kForgetAfterMs) {
            m_healthNotifiedKeys.clear();
            m_healthDismissedKey.clear();
        }
    }

    talq::AlertEscalationInputs esc;
    esc.faultPresent    = faultPresent;
    esc.faultIsTerminal = terminal;
    esc.faultHeldMs     = m_healthFaultSince.isValid() ? m_healthFaultSince.elapsed() : 0;
    esc.alreadyNotified = faultPresent && m_healthNotifiedKeys.contains(key);
    esc.bannerDismissed = faultPresent && key == m_healthDismissedKey;
    const talq::AlertPlan plan = talq::decideAlert(esc);

    if (plan.sendNotification && m_notifications) {
        // Marked as spent ONLY if it actually went out. notifyConnectionFault
        // returns false when the user has notifications switched off, and
        // burning the one-per-fault budget on a popup nobody saw would leave
        // the tray disc as the only surface that ever mentions it.
        if (m_notifications->notifyConnectionFault(tr("TalQ connection problem"), text))
            m_healthNotifiedKeys.insert(key);
    }
    if (m_notifications)
        m_notifications->setConnectionAlarm(plan.trayAlarm, shortReason);

    if (!faultPresent) {
        m_healthKey.clear();
        m_healthBanner->hide();
        return;
    }

    m_healthKey = key;
    if (!plan.showBanner) {
        m_healthBanner->hide();
        return;
    }

    m_healthLabel->setText(text);
    if (m_healthAction)
        m_healthAction->setVisible(showAction);
    m_healthBanner->show();
    m_healthBanner->raise();   // keep above sibling painter widgets
}

void MainWindow::showWelcome()
{
    if (!m_home) return;
    if (m_header) m_header->hide();   // no chat, no chat header (also at the start)
    m_home->show();
    refreshHome();
}

void MainWindow::showThemeToast(const QString &name)
{
    showToast(tr("  Theme: %1  ").arg(name));
}

// Brief, theme-tinted confirmation pill, top-centre, auto-hiding. Honors
// reduced-motion by not animating (plain show/hide).
//
// The hide timer is one restartable member, not a singleShot per call: "Image
// copied" follows "Copying image..." on the same label, and a singleShot left
// over from the first would hide the second a moment after it appeared.
void MainWindow::showToast(const QString &text)
{
    showToastFor(text, 1600);
}

void MainWindow::quietNotice(const QString &title, const QString &text)
{
    if (!m_notifications || !m_notifications->notifySilently(title, text))
        showToastFor(text, 4000);
}

void MainWindow::showToastFor(const QString &text, int ms)
{
    PainterTheme t(m_themeId, m_fontScale);
    auto hx = [](const QColor &c){ return c.name(QColor::HexRgb); };
    if (!m_toast) {
        m_toast = new QLabel(this);
        m_toast->setAttribute(Qt::WA_TransparentForMouseEvents);
        m_toast->setAlignment(Qt::AlignCenter);
        // A toast can carry a server-supplied name (a voice message's room); a QLabel left on
        // AutoText would parse one that looks like markup as HTML.
        m_toast->setTextFormat(Qt::PlainText);
        m_toastHideTimer = new QTimer(this);
        m_toastHideTimer->setSingleShot(true);
        m_toastHideTimer->setInterval(1600);
        connect(m_toastHideTimer, &QTimer::timeout, m_toast, &QWidget::hide);
    }
    m_toast->setText(text);
    // High-contrast accent pill (controlInk on accent), top-centre so it's
    // unmistakable. Transient confirmation, so the One-Signal accent is fine.
    m_toast->setStyleSheet(QString(
        "background:%1;color:%2;border:none;border-radius:14px;"
        "padding:9px 22px;font-size:14px;font-weight:700;letter-spacing:0.3px;")
        .arg(hx(t.accent), hx(t.inkOn(t.accent))));
    m_toast->adjustSize();
    m_toast->move((width() - m_toast->width()) / 2, 28);
    m_toast->raise();
    m_toast->show();
    m_toastHideTimer->start(ms);   // each toast sets its own time (showToast: 1600 ms)
}

void MainWindow::endVoiceRecording(const talq::voice::Place &openAfter)
{
    if (!m_recorder || !m_recorder->isRecording()) return;
    m_voiceOpenAtStop = openAfter;
    m_voiceStopping = true;
    m_recorder->stop();      // emits finished or failed before it returns
    m_voiceStopping = false;
}

void MainWindow::discardVoiceRecordingRoomGone()
{
    if (!m_recorder || !m_recorder->isRecording()) return;
    const talq::voice::Route route = talq::voice::routeFinished(
        m_recorder->elapsedMs(), m_voiceStart, m_voiceStart, /*startPresent*/ false);
    qInfo() << "Voice message: start room" << m_voiceStart.token
            << "is gone -- recording discarded after" << m_recorder->elapsedMs() / 1000 << "s";
    m_recorder->cancel();    // deletes the file; emits no finished
    sayVoiceRoute(route);    // a sub-second one is dropped without a word
}

void MainWindow::sayVoiceRoute(talq::voice::Route route)
{
    using talq::voice::Route;
    if (route != Route::SendAndSay && route != Route::DiscardAndSay) return;
    // The name the list has now (a rename since the start shows), else the one taken at the start:
    // a room that is gone is no longer in the list.
    QString room = m_conversations ? m_conversations->displayNameForToken(m_voiceStart.token)
                                   : QString();
    if (room.trimmed().isEmpty()) room = m_voiceRoomName;
    room = talq::voice::toastName(room);
    QString text;
    if (route == Route::DiscardAndSay) {
        text = room.isEmpty()
            ? tr("Voice message discarded: you are no longer in that conversation")
            : tr("Voice message discarded: you are no longer in %1").arg(room);
    } else if (!room.isEmpty() && m_voiceStart.threadId > 0
               && !m_voiceTopicTitle.trimmed().isEmpty()) {
        text = tr("Voice message sent to %1, topic %2")
                   .arg(room, talq::voice::toastName(m_voiceTopicTitle));
    } else {
        text = room.isEmpty() ? tr("Voice message sent")
                              : tr("Voice message sent to %1").arg(room);
    }
    // From the event loop: the navigation that ended the recording shows and raises its own widgets
    // after this (the update banner among them), which would cover a toast shown now.
    QTimer::singleShot(0, this, [this, text]() { showToastFor(text, 4000); });
}

// Re-apply theme tokens to the QSS-styled sidebar chrome. These widgets are
// QWidgets (not QPainter) so they don't follow the painter theme; without
// this, the search field, sidebar icon buttons (incl. their hover/pressed
// states), profile name, avatar, and splitter handle keep their build-time
// colours after a theme switch.
// Unread button (#190): mirrors the CURRENT view, whoever changed it. On = the calm accent
// chip pair (accentSoft fill, accentSoftInk ink, scored together in theme-conformance-test),
// the same on hover and press so the state never seems to drop under the pointer. Off = the
// plain sbIcon look, lit (accent ink) while anything counted is unread anywhere.
void MainWindow::styleUnreadButton()
{
    if (!m_unreadBtn || !m_sidebar)
        return;
    PainterTheme t(m_themeId, m_fontScale);
    auto hx = [](const QColor &c) { return c.name(QColor::HexRgb); };
    const bool on = m_sidebar->filterMode() == SidebarPainter::FilterUnread;
    const bool lit = m_conversations && m_conversations->totalUnread() > 0;
    m_unreadBtn->setChecked(on);
    const QString keys = QKeySequence(QString::fromLatin1(kUnreadViewKeys))
                             .toString(QKeySequence::NativeText);
    m_unreadBtn->setToolTip((on ? tr("Show all") : tr("Show unread only"))
                            + QStringLiteral(" (") + keys + QLatin1Char(')'));
    const QString font = QStringLiteral(
        "border-radius:8px;font-size:14px;font-family:'Segoe Fluent Icons',"
        "'Segoe MDL2 Assets','Segoe UI Symbol';");
    if (on)
        m_unreadBtn->setStyleSheet(QString(
            "QPushButton{background:%1;color:%2;border:none;%3}"
            "QPushButton:hover,QPushButton:pressed{background:%1;color:%2;}")
            .arg(hx(t.accentSoft), hx(t.accentSoftInk), font));
    else
        m_unreadBtn->setStyleSheet(QString(
            "QPushButton{background:transparent;color:%1;border:none;%5}"
            "QPushButton:hover{background:%2;color:%3;}"
            "QPushButton:pressed{background:%4;}")
            .arg(hx(lit ? t.accentText : t.textSecondary), hx(t.bgHover),
                 hx(lit ? t.accentText : t.textPrimary), hx(t.bgSelected), font));
}

void MainWindow::restyleChrome()
{
    PainterTheme t(m_themeId, m_fontScale);
    auto hx = [](const QColor &c){ return c.name(QColor::HexRgb); };

    // Single source of truth: the whole app's widget chrome is generated
    // from PainterTheme and applied app-wide here, so every dialog/button/
    // input/menu tracks all four themes from one place. The few specific
    // theme-driven sheets below (search field, update banner) are component
    // styles layered on top — widget-level QSS wins over the app sheet.
    AppStyle::installRepolishFilter();
    qApp->setStyleSheet(AppStyle::sheet(t));

    if (m_uploadBar)
        m_uploadBar->setStyleSheet(QString(
            "QWidget#uploadBar{background:%1;}"
            "QWidget#uploadProgress{background:%2;border-radius:1px;}")
            .arg(hx(t.bgSecondary), hx(t.accent)));

    if (m_searchField) {
        m_searchField->setStyleSheet(talq::searchclear::sidebarPillStyleSheet(t));
        talq::searchclear::retint(m_searchField, t);   // the clear "x"
        // The round button the magnifier is while there is no room for the field: the field's own ground.
        const QString glyph = QStringLiteral("color:%1;font-size:13px;"
            "font-family:'Segoe Fluent Icons','Segoe MDL2 Assets','Segoe UI Symbol';").arg(hx(t.textSecondary));
        m_railSearchBtn->setStyleSheet(QStringLiteral(
            "QPushButton{background:%1;border:1px solid %2;border-radius:16px;%3}"
            "QPushButton:hover{background:%4;}").arg(hx(t.bgSecondary), hx(t.divider), glyph, hx(t.bgHover)));
    }
    if (m_searchResults)
        m_searchResults->setStyleSheet(QStringLiteral(
            "QListWidget { background: %1; color: %2; border: 1px solid %3; border-radius: 6px; }"
            "QListWidget::item { padding: 6px 10px; }"
            "QListWidget::item:selected { background: %4; }"
            // The non-selectable "No matches" placeholder (Qt::NoItemFlags,
            // same idiom as SharePickerDialog::addEmptyPlaceholder) has no
            // :disabled rule to fall back to here, so it read in the same
            // full-strength textPrimary as real hits — unlike the sidebar's
            // and the emoji picker's empty states, both muted. Match them.
            "QListWidget::item:disabled { color: %5; }"
        ).arg(hx(t.bgSecondary), hx(t.textPrimary), hx(t.divider), hx(t.bgSelected),
              hx(t.textSecondary)));

    // Selection bar's four icons are baked QIcons (VectorIcons, tinted so
    // they actually track the theme -- see SelectionBarWidget's own comment
    // for why), not QSS, so they need this explicit re-tint hook same as
    // every other per-instance chrome refresh in this function.
    if (m_selectionBar) m_selectionBar->retheme(t);

    const QString iconQSS = QString(
        "QPushButton{background:transparent;color:%1;border:none;"
        "border-radius:8px;font-size:14px;"
        "font-family:'Segoe Fluent Icons','Segoe MDL2 Assets','Segoe UI Symbol';}"
        "QPushButton:hover{background:%2;color:%3;}"
        "QPushButton:pressed{background:%4;}")
        .arg(hx(t.textSecondary), hx(t.bgHover), hx(t.textPrimary),
             hx(t.bgSelected));
    if (m_sidebarCol)
        for (auto *b : m_sidebarCol->findChildren<QPushButton*>(QStringLiteral("sbIcon")))
            b->setStyleSheet(iconQSS);
    if (m_navBox)     // on the strip it is no child of the list
        for (auto *b : m_navBox->findChildren<QPushButton*>())
            if (b != m_callsBtn) b->setStyleSheet(iconQSS);
    if (m_callsBtn) m_callsBtn->setTheme(PainterTheme(m_themeId, 1.0), callsShown());
    if (m_callsBack) {
        const PainterTheme th(m_themeId, 1.0);
        m_callsBack->setStyleSheet(QStringLiteral(
            "QPushButton { border: none; background: transparent; color: %1; font-size: 14px; font-weight: 600; text-align: left; padding: 0 2px; border-radius: 8px; }"
            "QPushButton:hover { background: %2; }").arg(th.textPrimary.name(), th.bgHover.name(QColor::HexArgb)));
    }

    // Filter trigger: tint accent while a non-default sort/filter is active so
    // the funnel reads as "engaged" without opening the menu.
    if (m_filterBtn && m_sidebar) {
        const bool active = m_sidebar->filterMode() != SidebarPainter::FilterAll
                         || m_sidebar->sortMode()   != SidebarPainter::SortRecent;
        if (active)
            m_filterBtn->setStyleSheet(QString(
                "QPushButton{background:transparent;color:%1;border:none;"
                "border-radius:8px;font-size:14px;font-family:'Segoe Fluent Icons',"
                "'Segoe MDL2 Assets','Segoe UI Symbol';}"
                "QPushButton:hover{background:%2;color:%1;}"
                "QPushButton:pressed{background:%3;}")
                .arg(hx(t.accentText), hx(t.bgHover), hx(t.bgSelected)));
    }

    styleUnreadButton();

    // m_filterMenu previously carried its own near-duplicate of the app-wide
    // QMenu sheet here (same ground/radius/padding, off by 2px on item
    // padding) plus the only item:checked rule in the app. That rule is now
    // in AppStyle's own QMenu block, so this menu needs no per-instance
    // stylesheet at all -- it already re-inherits qApp's sheet on every
    // theme switch via restyleChrome(), same as every other QMenu.

    if (m_profileNameLabel)
        m_profileNameLabel->setStyleSheet(QString(
            "color:%1;font-size:14px;font-weight:600;letter-spacing:0.1px;")
            .arg(hx(t.textPrimary)));

    if (m_sidebarCol) {
        // One ground from top to bottom, so the strip of folders beside it reads as another column at the top too.
        QPalette ground = palette();
        ground.setColor(QPalette::Window, t.bgSidebar);
        m_sidebarCol->setPalette(ground);
        for (StatusDot *dot : { m_statusDot, m_otherDot }) dot->setRingColor(m_stripOn ? t.bgPrimary : t.bgSidebar);
        m_otherDot->setColor(t.accent);
        if (auto *av = m_profileAvatarLabel)
            av->setStyleSheet(QString("border-radius:18px;background:%1;")
                                  .arg(hx(t.accentText)));
    }

    if (m_splitter)
        m_splitter->setStyleSheet(QString("QSplitter::handle{background:%1;}")
                                      .arg(hx(t.divider)));

    if (m_offlineBanner) {
        // Quiet, neutral strip (as in common chat apps): a muted secondary-surface fill
        // with a hairline divider and soft secondary text — informational, not
        // an alarm. No red: offline is a transient background state here, not an
        // error the user must act on.
        m_offlineBanner->setStyleSheet(QString(
            "QWidget#offlineRoot{background:%1;border-bottom:1px solid %2;}"
            "QLabel#offlineLabel{color:%3;font-size:12px;font-weight:500;"
            "letter-spacing:0.2px;background:transparent;}")
            .arg(hx(t.bgSecondary), hx(t.divider), hx(t.textSecondary)));
    }

    if (m_healthBanner) {
        // Amber, not danger. Every degraded-subsystem cue in this app is amber
        // (camera/mic banners, the quality chip, the Home LEDs) and red is
        // reserved for things the user must stop and act on. A 4px amber left
        // stripe over a neutral surface is the same shape as the camera and mic
        // banners, so it reads as one family rather than a new alarm.
        // Text stays textPrimary ON bgSecondary — a pair the theme conformance
        // suite already scores — rather than amber-on-surface, which is a
        // contrast risk in the lighter themes.
        m_healthBanner->setStyleSheet(QString(
            "QWidget#healthRoot{background:%1;border-bottom:1px solid %2;"
            "border-left:4px solid %3;}"
            "QLabel#healthLabel{color:%4;font-size:12px;font-weight:500;"
            "background:transparent;}"
            "QPushButton#healthAction{color:%5;border:1px solid %2;"
            "border-radius:7px;padding:5px 12px;font-weight:600;"
            "background:transparent;}"
            "QPushButton#healthAction:hover{color:%4;border-color:%3;}"
            "QPushButton#healthClose{color:%5;border:none;background:transparent;"
            "font-size:13px;}"
            "QPushButton#healthClose:hover{color:%4;}")
            .arg(hx(t.bgSecondary), hx(t.divider), hx(t.amber),
                 hx(t.textPrimary), hx(t.textSecondary)));
    }

    if (m_roomNoticeBar) {
        m_roomNoticeBar->setStyleSheet(QString(
            "QWidget#rnRoot{background:%1;border-top:2px solid %2;}"
            "QLabel#rnLabel{color:%3;font-size:13px;}"
            "QPushButton#rnKeep{background:%4;color:%5;border:none;"
            "border-radius:7px;padding:7px 16px;font-weight:700;}"
            "QPushButton#rnKeep:hover{background:%6;}")
            .arg(hx(t.bgSecondary), hx(t.amber), hx(t.textPrimary),
                 hx(t.accent), hx(t.inkOn(t.accent)),
                 hx(t.accent.lighter(118))));
    }

    if (m_updateBanner) {
        const QString accentHi = t.accent.lighter(118).name(QColor::HexRgb);
        m_updateBanner->setStyleSheet(QString(
            "QWidget#ubRoot{background:%1;border-top:1px solid %2;"
            "border-bottom:1px solid %2;}"
            "QLabel#ubGlyph{color:%2;font-size:20px;"
            "font-family:'Segoe Fluent Icons','Segoe MDL2 Assets','Segoe UI Symbol';}"
            "QLabel#ubLabel{color:%3;font-size:14px;}"
            "QPushButton#ubInstall{background:%2;color:%4;border:none;"
            "border-radius:7px;padding:8px 20px;font-weight:700;}"
            "QPushButton#ubInstall:hover{background:%5;}"
            "QPushButton#ubGhost{color:%6;border:none;padding:7px 12px;"
            "font-weight:600;background:transparent;}"
            "QPushButton#ubGhost:hover{color:%3;}"
            "QPushButton#ubClose{color:%6;border:none;background:transparent;"
            "font-size:13px;}"
            "QPushButton#ubClose:hover{color:%3;}"
            "QProgressBar#ubProgress{background:%7;border:1px solid %8;"
            "border-radius:6px;color:%3;text-align:center;}"
            "QProgressBar#ubProgress::chunk{background:%2;border-radius:5px;}")
            .arg(hx(t.bgSurface), hx(t.accent), hx(t.textPrimary),
                 hx(t.inkOn(t.accent)), accentHi, hx(t.textTime),
                 hx(t.bgSecondary), hx(t.divider)));
    }
}

void MainWindow::switchToLogin()
{
    m_chatMode = false;
    if (m_searchField)
        m_searchField->clear();   // also drops the people found for it
    showNormal();
    setMinimumWidth(380);
    resize(460, 520);
    if (auto *screen = QApplication::primaryScreen()) {
        QRect geo = screen->availableGeometry();
        move(geo.center() - QPoint(230, 260));
    }
    m_stack->setCurrentWidget(m_loginWidget);
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    saveWindowState();  // always save, even when closing to tray
    // A requested quit closing the windows (tray Quit, the installer): the shutdown
    // watchdog is already armed, so this process ends within seconds whatever this
    // close does. With close-to-tray the close below only minimises, Qt 6 can then
    // drop the quit, and aboutToQuit may never come before the watchdog's exit:
    // stop folder sync here, in both branches (D18).
    const bool quitRequested = talq::g_shutdownWatchdogArmed.load(std::memory_order_relaxed);
    if (quitRequested)
        stopFolderSyncForQuit();
    // qApp->quit() asks every window to close, and a closeEvent() that ignores the
    // close cancels the quit: the minimise below made tray Quit do nothing until the
    // watchdog's force-exit (aboutToQuit never came). A requested quit must close.
    if (quitRequested)
        qInfo() << "[SHUTDOWN] main window: closing for the requested quit";
    if (m_chatMode && m_closeBehavior != CloseBehavior::Mode::Quit && !quitRequested) {
        event->ignore();
        // Capture fullscreen separately — isMaximized() returns false while
        // fullscreen, so without this we'd silently downgrade fullscreen
        // users to "normal" on restore from tray.
        m_wasFullScreen = isFullScreen();
        m_wasMaximized = !m_wasFullScreen && isMaximized();
        if (m_closeBehavior == CloseBehavior::Mode::MinimizeToTray) {
            // Hidden: no taskbar button and no Alt+Tab entry; the tray icon (with
            // its unread badge) shows it again. The status popover is its own
            // top-level window and would stay on the desktop.
            if (m_statusPopover)
                m_statusPopover->hide();
            hide();
        } else {
            // Minimized: the window KEEPS its taskbar button, so the unread-count
            // overlay badge stays visible there. The tray icon still offers
            // Show / Quit.
            showMinimized();
        }
    } else {
        // A real close: the window goes away and, as the last one, quits the app.
        // Set BEFORE the hide that follows, so it starts no folder-sync push (D18).
        m_folderSyncQuitting = true;
        event->accept();
    }
}

void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    // The status popover is its own top-level window; minimizing TalQ
    // would otherwise leave it floating on the desktop.
    if (event->type() == QEvent::WindowStateChange
        && (windowState() & Qt::WindowMinimized)
        && m_statusPopover)
        m_statusPopover->hide();
    // Activation refresh: the 60 s user-status poll is fine for users
    // who keep TalQ in the foreground, but anyone returning from another
    // app or from a long sleep wants the sidebar dots to reflect "now",
    // not "up to a minute ago". Trigger one out-of-band refresh on
    // ActivationChange when we become the active window, but rate-limit
    // to once per 5 s so a busy desktop's repeated focus toggles don't
    // pile up redundant in-flight HTTP requests.
    if (event->type() == QEvent::ActivationChange && isActiveWindow()
        && m_conversations) {
        // bug 13 — TalQ came to the foreground: if we auto-flipped to Away
        // while idle, restore to Online immediately (no-op otherwise).
        if (m_userStatus)
            m_userStatus->tryRestoreFromAutoAway();
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - m_lastActivationStatusRefreshMs >= 5000) {
            m_lastActivationStatusRefreshMs = now;
            m_conversations->refreshUserStatuses();
            // Multi-instance sync: pull OUR OWN status too, so a status set on
            // another TalQ/Talk instance of this account shows here the moment we
            // alt-tab back (not only on the 60 s heartbeat). keepAlive=false —
            // the tryRestoreFromAutoAway() above already handles "user is back",
            // this is purely a read. Shares the 5 s rate limit.
            if (m_userStatus)
                m_userStatus->refreshFromServer(false);
            // bug 1 — also re-sync the OPEN room on activation. The
            // open room's only live path is the long-poll; if it stalled while
            // we were away (sleep/wake, network blip) the room would show stale
            // messages until a full conversation switch. refreshLatest()
            // reconciles it and restarts the poller. Shares the 5 s limit.
            if (m_messages)
                m_messages->refresh();
            // Re-sync the CONVERSATION LIST on activation too. A new group
            // created on another device generates no push to its creator, and
            // a reply in a mention-only group may produce no push at all — so
            // the list previously only updated on the 30 s fallback timer (or a
            // restart). Refreshing the moment the user returns to TalQ makes a
            // newly-created/just-active conversation appear right away. Shares
            // the 5 s rate limit; ConversationListModel coalesces if a refresh
            // is already in flight.
            if (m_conversations)
                m_conversations->refresh();
            // 0.52.7 — refresh the OPEN conversation's TOPIC list too, so the
            // per-topic unread counters on the topic bar are current when the user
            // returns (they only recomputed on conversation-open before). Debounced
            // (shared with the live-message path) + gated on m_showTopics.
            if (m_showTopics)
                m_topicUnreadDebounce.start();
            // Avatars only ever lived in each painter's in-memory cache and
            // were never invalidated, so a group/user avatar changed elsewhere
            // stayed stale until restart. Mark them stale on focus; the next
            // paint re-fetches in the background (the current image stays up
            // until the new one loads). A 15-min TTL inside the painters covers
            // the always-focused case.
            if (m_sidebar)     m_sidebar->invalidateAvatars();
            if (m_header)      m_header->invalidateAvatars();
            if (m_chatPainter) m_chatPainter->invalidateAvatars();
        if (m_home)        m_home->forgetPictures();
            // Re-check the server the moment the user returns (laptop wake,
            // network change): an active /status.php probe confirms reachability
            // without waiting for one of the refreshes above to fail/succeed.
            if (m_api) m_api->probeReachability();
        }
    }
    // Folder sync (D18, D36). Its own block, outside the 5 s rate limit above and
    // its m_conversations condition: the controller keeps its own 2-minute
    // activation gap and judges every pause, backoff and the in-flight guard
    // itself, so nothing here looks at focus, pauses or the window state.
    // (Settings sync judges "in front" for the whole application instead:
    // checkSettingsSyncFront.)
    if (event->type() == QEvent::ActivationChange && m_folderSync) {
        if (isActiveWindow()) {
            // Active again: a quit this window flagged did not happen. A cancelled
            // Windows shutdown (commitDataRequest) never hides or shows the window,
            // so showEvent cannot clear its flag; this does. Only the MEMBER: a quit
            // that was really requested still reads as one through the shutdown
            // watchdog's flag (never cleared), and a controller stopped for a quit
            // stays detached (m_folderSyncStopped), so no hook can start a cycle then.
            m_folderSyncQuitting = false;
            if (talq::folderSyncHookDue(talq::FolderSyncWindowEvent::Activated, true, folderSyncQuitting()))
                m_folderSync->onWindowActivated();   // a pull, at most every 2 minutes
        } else if (!folderSyncQuitting()) {
            // D36: losing the focus to this app's OWN window (Settings, a name
            // prompt, a message box) is not a deactivation. Whether
            // QApplication::activeWindow() already names the new window inside this
            // event is not verified, so it is read one event-loop turn later.
            QTimer::singleShot(0, this, [this]() {
                if (m_folderSync
                    && talq::folderSyncHookDue(talq::FolderSyncWindowEvent::Deactivated,
                                               QApplication::activeWindow() != nullptr,
                                               folderSyncQuitting()))
                    m_folderSync->onWindowDeactivated();   // a push, only if one is pending
            });
        }
    }
}

void MainWindow::hideEvent(QHideEvent *event)
{
    QMainWindow::hideEvent(event);
    // Every hide: a minimise (close-to-tray minimises, and Qt sends a spontaneous
    // hide for it) and a real close. switchToLogin() does not hide the window (it
    // calls showNormal()).
    if (m_statusPopover) m_statusPopover->hide();
    // Folder sync (D18): a hide pushes a pending change. A minimise (close-to-tray
    // minimises) sends a hide AND a deactivation, so the hook may run twice; the
    // controller's in-flight guard and push gap make the second a no-op. Nothing
    // while quitting, and nothing once detachFolders() has run (the controller is
    // Off then and the hook does nothing).
    if (m_folderSync
        && talq::folderSyncHookDue(talq::FolderSyncWindowEvent::Hidden, false, folderSyncQuitting()))
        m_folderSync->onWindowDeactivated();
    // Settings sync: a hide is leaving the front only when no other TalQ window (the call window,
    // say) is active; the application-wide check decides.
    checkSettingsSyncFront();
}

bool MainWindow::nativeEvent(const QByteArray &eventType, void *message, qintptr *result)
{
#ifdef Q_OS_WIN
    const MSG *msg = static_cast<const MSG *>(message);
    if (msg && msg->message == WM_WTSSESSION_CHANGE && m_userStatus) {
        switch (msg->wParam) {
        case WTS_SESSION_LOCK:       m_userStatus->setSessionLocked(true); break;
        case WTS_SESSION_UNLOCK:     m_userStatus->setSessionLocked(false); break;
        case WTS_REMOTE_DISCONNECT: m_userStatus->setRemoteSessionDisconnected(true); break;
        case WTS_REMOTE_CONNECT:    m_userStatus->setRemoteSessionDisconnected(false); break;
        // Back at the physical console after a remote session: no longer disconnected.
        case WTS_CONSOLE_CONNECT:   m_userStatus->setRemoteSessionDisconnected(false); break;
        default: break;
        }
    }
    // Windows broadcasts the registered "TaskbarButtonCreated" message every
    // time our taskbar button appears — first show, restore from the tray, or
    // an Explorer restart. The unread overlay badge (ITaskbarList3::
    // SetOverlayIcon) only persists while that button exists, so we re-assert
    // it here. This is the documented requirement that was missing, and the
    // reason the badge never showed: badges pushed while the window was hidden
    // in the tray were dropped, and nothing re-applied them on restore.
    if (m_taskbarButtonCreatedMsg && m_notifications) {
        if (msg && msg->message == m_taskbarButtonCreatedMsg)
            m_notifications->reapplyTaskbarOverlay();
    }
#endif
    return QMainWindow::nativeEvent(eventType, message, result);
}

void MainWindow::showEvent(QShowEvent *event)
{
    QMainWindow::showEvent(event);
    // Shown again: a close with close-to-tray off did not quit after all (a call
    // window kept the app running, and the main window came back). This clears the
    // MEMBER only. A cancelled Windows shutdown never hides or shows the window, so
    // it is cleared on the next activation instead (changeEvent). Neither place
    // touches the shutdown watchdog's flag (a requested quit, never cleared) or
    // m_folderSyncStopped (cleared only by a new attach).
    m_folderSyncQuitting = false;
#ifdef Q_OS_WIN
    // Belt-and-suspenders alongside the TaskbarButtonCreated handler: re-assert
    // the overlay badge when the window is shown again after close-to-tray.
    // Deferred one event-loop turn so the freshly-created taskbar button exists
    // by the time we push the icon.
    if (m_notifications) {
        QPointer<NotificationManager> n(m_notifications);
        QTimer::singleShot(0, this, [n]() { if (n) n->reapplyTaskbarOverlay(); });
    }
#endif
}

void MainWindow::restoreFromTray()
{
    if (m_wasFullScreen)
        showFullScreen();
    else if (m_wasMaximized)
        showMaximized();
    else
        showNormal();
    raise();
    activateWindow();
}

void MainWindow::followRing()
{
    if (m_otherRing) {
        if (m_callManager->state() == CallManager::Idle) return;
        m_otherRing.reset();      // a call of this account takes the card
        m_otherAccounts->stopRinging();
        m_ringCard->hide();
    }
    if (m_callManager->state() != CallManager::Incoming) {
        m_ringCard->hide();
        return;
    }
    if (m_ringCard->isVisible()) return;
    const QString token = m_callManager->callToken();
    const bool group = m_conversations->conversationTypeForToken(token) != 1;
    const QString caller = m_callManager->remotePeerName(), room = m_conversations->displayNameForToken(token);
    m_ringCard->ring(group && !room.isEmpty() ? room : caller, token, group, caller, m_callManager->callHasVideo());
    m_callManager->setUserActionReady();
    fetchRingPicture(token);
    if (!isActiveWindow()) QApplication::alert(this);
}

void MainWindow::fetchRingPicture(const QString &token)
{
    const QString path = talq::avatarpaths::roomPath(token, QDateTime::currentSecsSinceEpoch());
    if (path.isEmpty()) return;
    QNetworkReply *reply = m_api->getAbsoluteUrl(path, 20'000);
    connect(reply, &QNetworkReply::finished, this, [this, reply, token]() {
        reply->deleteLater();
        // Another call may ring by now.
        if (reply->error() != QNetworkReply::NoError || !m_ringCard->isVisible() || m_callManager->callToken() != token) return;
        QBuffer buffer;
        buffer.setData(reply->readAll());
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer);
        if (reader.format().startsWith("svg"))
            reader.setScaledSize(talq::avatarpaths::rasterSizeForVector(reader.size(), 128));
        const QImage picture = reader.read();
        if (!picture.isNull()) m_ringCard->setPicture(picture);
    });
}

void MainWindow::openConversation(const QString &token)
{
    // #182: a room opened by code (a notification, a toast, a link) names its own place: a pull
    // armed by an earlier click in the chat list must not move it.
    m_topicPullToken.clear();
    // Bring window to front — Windows blocks focus stealing, so use SetForegroundWindow.
    // Restore path branches on three cases so fullscreen/maximized survive:
    //   1. Minimized: clear the WindowMinimized flag — Qt retains the
    //      prior fullscreen/maximized bit through the minimize cycle, so
    //      we resume in whatever state we left.
    //   2. Hidden (close-to-tray): consult the explicit m_wasFullScreen /
    //      m_wasMaximized snapshot captured in closeEvent.
    //   3. Already visible: just raise() — don't touch state at all,
    //      otherwise we'd drop fullscreen on a click-while-visible.
    if (isMinimized()) {
        setWindowState(windowState() & ~Qt::WindowMinimized);
    } else if (!isVisible()) {
        if (m_wasFullScreen)
            showFullScreen();
        else if (m_wasMaximized)
            showMaximized();
        else
            showNormal();
    }
    raise();
    activateWindow();
#ifdef Q_OS_WIN
    // Force foreground on Windows (bypasses focus stealing prevention)
    SetForegroundWindow(reinterpret_cast<HWND>(winId()));
#endif

    if (token.isEmpty()) return;

    // Find the conversation in the model and select it
    int count = m_conversations->rowCount();
    for (int i = 0; i < count; ++i) {
        QModelIndex idx = m_conversations->index(i, 0);
        QString t = idx.data(ConversationListModel::TokenRole).toString();
        if (t == token) {
            QString name    = idx.data(ConversationListModel::DisplayNameRole).toString();
            QString userId  = idx.data(ConversationListModel::ActorIdRole).toString();
            int convType    = idx.data(ConversationListModel::TypeRole).toInt();
            QString status  = idx.data(ConversationListModel::UserStatusRole).toString();
            QString statusMessage = m_conversations->userStatusMessageForToken(token);
            QString statusIcon    = m_conversations->userStatusIconForToken(token);
            m_sidebar->setSelectedIndex(i);
            // Selecting a row does not make it visible: it may sit in a closed
            // folder. This opens that folder (persisted by the store, via the
            // sidebar's folderToggled) and scrolls the row on screen. A no-op
            // unless the list is grouped by folders. Every programmatic open
            // (notification click, jump to chat, call join, search hit, new
            // chat, reminders) comes through here.
            m_sidebar->revealToken(token);
            onConversationSelected(token, name, userId, convType, status, statusMessage, statusIcon);
            return;
        }
    }
}

void MainWindow::saveWindowState()
{
    if (!m_chatMode || !m_geometrySaveEnabled) return;

    m_settings.beginGroup("WindowGeometry");
    if (isMaximized()) {
        m_settings.setValue("savedVisibility", 4);
    } else {
        m_settings.setValue("savedX", x());
        m_settings.setValue("savedY", y());
        m_settings.setValue("savedWidth", width());
        m_settings.setValue("savedHeight", height());
        m_settings.setValue("savedVisibility", 2);
    }
    // Final flush of the splitter widths. The splitterMoved debouncer
    // already writes during normal use; this catches the rare case where
    // the user resized < 250 ms before closing the window.
    if (m_splitter)
        m_settings.setValue("splitterState", m_splitter->saveState());
    m_settings.endGroup();
}

void MainWindow::restoreChatGeometry()
{
    m_geometrySaveEnabled = false;
    setMinimumWidth(500);

    m_settings.beginGroup("WindowGeometry");
    int w = qMax(m_settings.value("savedWidth", 1000).toInt(), 500);
    int h = qMax(m_settings.value("savedHeight", 700).toInt(), 400);
    int sx = m_settings.value("savedX", -1).toInt();
    int sy = m_settings.value("savedY", -1).toInt();
    int vis = m_settings.value("savedVisibility", 2).toInt();
    m_settings.endGroup();

    // Set windowed geometry first, on a screen that is there NOW. The saved spot (the frame's
    // corner) can be on a monitor that has gone or moved since: put back as it was, the window
    // opens out of reach, and so does its normal size behind a maximized or minimized start.
    // The screen is the one holding the saved rect's centre, else the primary; the size is
    // bounded to THAT screen's work area and the corner kept inside it. The frame is not known
    // before the first show, so the plain show() below looks again with the real one.
    const bool savedSpot = (sx != -1 || sy != -1);
    QScreen *screen = savedSpot ? QGuiApplication::screenAt(QRect(sx, sy, w, h).center())
                                : nullptr;
    if (!screen) screen = QApplication::primaryScreen();
    if (screen && savedSpot) {
        const QRect placed = talq::screenfit::placeSavedWindow(QPoint(sx, sy), QSize(w, h),
                                                               screen->availableGeometry());
        resize(placed.size());
        move(placed.topLeft());
    } else if (screen) {
        // First launch: center on screen
        const QRect geo = screen->availableGeometry();
        w = qMin(w, geo.width());
        h = qMin(h, geo.height());
        resize(w, h);
        move(geo.center() - QPoint(w / 2, h / 2));
    } else {
        resize(w, h);
        if (savedSpot) move(sx, sy);
    }

    if (m_startMinimizedPending) {
        // To the taskbar, not the screen, and never activated: a TalQ that the
        // updater restarted must not jump in front of whatever the user is
        // working in. A maximized window keeps that bit through the minimize,
        // so restoring it from the taskbar brings it back maximized.
        m_startMinimizedPending = false;
        m_wasMaximized = (vis == 4);
        setAttribute(Qt::WA_ShowWithoutActivating, true);
        setWindowState((vis == 4 ? Qt::WindowMaximized : Qt::WindowNoState)
                       | Qt::WindowMinimized);
        show();
        setAttribute(Qt::WA_ShowWithoutActivating, false);
    } else if (vis == 4) {
        // Restore maximized state if that was the last state
        showMaximized();
    } else {
        show();
        // The frame is known now: the title bar and the edges inside the work area, and once
        // more when the event loop is back (the frame can still settle around the first show).
        // Not for the maximized or minimized starts: the placement above is all they get.
        talq::screenfit::keepWindowOnScreen(this);
        QTimer::singleShot(0, this, [this]() { talq::screenfit::keepWindowOnScreen(this); });
    }

    // Delay enabling geometry save to avoid saving during restore
    QTimer::singleShot(500, this, [this]() {
        m_geometrySaveEnabled = true;
    });
}

void MainWindow::applyFontScale(qreal scale)
{
    m_fontScale = scale;
    m_chatPainter->setFontScale(m_fontScale);

    // Scale composer font to match chat zoom (base px is owned by
    // ComposerWidget so the two sides can't desync).
    QFont inputFont = m_composer->font();
    inputFont.setPixelSize(qRound(ComposerWidget::kBaseInputPx * m_fontScale));
    m_composer->setInputFont(inputFont);

    m_settings.beginGroup("Theme");
    m_settings.setValue("fontScale", m_fontScale);
    m_settings.endGroup();
}

void MainWindow::applyTheme(bool dark)
{
    applyThemeId(dark ? PainterTheme::Theme::Vivid : PainterTheme::Theme::Paper);
}

void MainWindow::applyThemeId(PainterTheme::Theme t, bool fromSync)
{
    if (m_themeId == t) {
        // Settings sync's M5b: a synced theme equal to the one in effect is still STORED (an unset
        // setting showing its default), or the store would stay unset and every cycle would apply
        // it again.
        if (fromSync) {
            m_settings.beginGroup("Theme");
            m_settings.setValue("theme", PainterTheme::themeId(t));
            m_settings.setValue("darkMode", m_darkMode);
            m_settings.endGroup();
        }
        return;
    }
    m_themeId = t;
    m_darkMode = (t != PainterTheme::Theme::Paper);
    // Stored first: the palette change below makes Settings read it to paint itself anew.
    m_settings.beginGroup("Theme");
    m_settings.setValue("theme", PainterTheme::themeId(t));
    m_settings.setValue("darkMode", m_darkMode);
    m_settings.endGroup();
    m_sidebar->setTheme(t);
    m_callsList->setTheme(t);
    m_header->setTheme(t);
    m_chatPainter->setTheme(t);
    m_topicColumn->setTheme(t);
    nameChatList(m_sidebarSqueezed && !m_listOpen);
    m_folderStrip->setTheme(t);
    m_accountStrip->setTheme(t);
    m_accountTabs->setTheme(t);
    m_topicPopup->setTheme(t);
    if (m_callWindow) m_callWindow->setTheme(t);
    if (m_ringCard) m_ringCard->setTheme(t);
    if (m_topicTabBar) m_topicTabBar->setTheme(t);   // bug 10
    if (m_cti) m_cti->setTheme(t);
    applyDarkPalette();
    restyleChrome();          // search field, sidebar icons, profile, splitter
    // A theme another device chose is applied quietly (the change itself is the sign); a pick here
    // (Settings, Ctrl+D, the sidebar swatch) is a local change for settings sync.
    if (!fromSync) {
        showThemeToast(PainterTheme::themeLabel(t));
        noteSettingsChange("theme");
    }
}

void MainWindow::applyDarkPalette()
{
    PainterTheme theme(m_themeId, 1.0);
    QPalette pal;
    pal.setColor(QPalette::Window, theme.bgPrimary);
    pal.setColor(QPalette::WindowText, theme.textPrimary);
    pal.setColor(QPalette::Base, theme.bgSurface);
    pal.setColor(QPalette::AlternateBase, theme.bgSecondary);
    pal.setColor(QPalette::Text, theme.textPrimary);
    pal.setColor(QPalette::Button, theme.bgSurface);
    pal.setColor(QPalette::ButtonText, theme.textPrimary);
    pal.setColor(QPalette::Highlight, theme.accent);
    // Matches AppStyle's selection-color, which moved to inkOn(accent).
    pal.setColor(QPalette::HighlightedText, theme.inkOn(theme.accent));
    pal.setColor(QPalette::PlaceholderText, theme.textMuted);
    pal.setColor(QPalette::Mid, theme.divider);
    // QPalette roles repurposed as a theme-token bag (same idiom as
    // Highlight/HighlightedText/Mid above) for the few custom painters that
    // read colours via the app QPalette instead of holding a PainterTheme
    // directly: TalqIconButton's danger chip and UserStatusManager::
    // colorFor's presence dots. "Spare" means unused by THIS codebase (grep
    // confirmed no existing setColor/color() call on these three roles) --
    // NOT unused by Qt itself. Link and LinkVisited are Qt's own roles for
    // rich-text hyperlink colour in QLabel/QTextBrowser, so Link is now
    // presence-green. The hazard this comment used to describe as "benign"
    // is now live: Message.cpp's <a href> build no longer carries an inline
    // colour (it was dark-tuned and unreadable on the light theme), so the
    // chat body would render its links presence-green if nothing else set
    // them. PainterTheme::richTextStyleSheet's `a` rule is what covers it,
    // and it is load-bearing for exactly that reason. The warning still
    // stands for the NEXT rich-text surface: any QLabel/QTextBrowser with
    // openExternalLinks and no explicit link colour inherits green here.
    pal.setColor(QPalette::BrightText, theme.danger);
    pal.setColor(QPalette::Link, theme.online);
    pal.setColor(QPalette::LinkVisited, theme.amber);
    QApplication::setPalette(pal);
}

// ── The colleague card ──────────────────────────────────────────────────────
//
// One card, opened from every avatar in the app. Built lazily and kept, so the
// wiring below happens once rather than per click, and so a card that is
// already on screen for someone else is simply re-pointed.
void MainWindow::showPersonCard(const QString &actorId, const QString &actorName,
                                const QRect &anchorGlobal)
{
    if (actorId.isEmpty())
        return;

    // The card is rebuilt per open rather than kept, because its parent has to
    // change with the caller: the conversation-info dialog is
    // application-modal, so a card parented to the window would be blocked by
    // it and simply never appear.
    if (m_personCard)
        m_personCard->close();
    QWidget *owner = QApplication::activeModalWidget();
    if (!owner)
        owner = this;

    {
        m_personCard = new PersonCardPopup(owner);
        m_personCard->setAttribute(Qt::WA_DeleteOnClose);
        m_personCard->setShiftStatus(m_auth->slot().isEmpty() ? m_shiftStatus : nullptr);

        connect(m_personCard, &PersonCardPopup::cardNeeded, this,
                [this](const QString &id) {
            if (m_cti) m_cti->fetchPersonCard(id);
        });

        connect(m_personCard, &PersonCardPopup::avatarNeeded,
                this, &MainWindow::fetchPersonCardAvatar);

        connect(m_personCard, &PersonCardPopup::pictureRequested, this,
                [this](const QString &id, const QString &name) {
            showPicture(false, id, name);
        });

        connect(m_personCard, &PersonCardPopup::messageRequested, this,
                [this](const QString &id) {
            // Prefer the conversation that already exists; creating a second
            // 1:1 with the same person is not something the server dedupes
            // for us in the sidebar the user is looking at.
            const QString existing = m_conversations
                                         ? m_conversations->oneToOneTokenForUserId(id)
                                         : QString();
            if (!existing.isEmpty()) {
                openConversation(existing);
                return;
            }
            m_api->createRoom(1, QString(), id, this,
                              [this](bool ok, const QString &token, const QString &) {
                if (!ok || token.isEmpty())
                    return;
                // The sidebar has never heard of a brand-new room, so it has
                // to be refreshed before there is anything to select.
                m_conversations->refresh();
                QTimer::singleShot(600, this, [this, token]() { openConversation(token); });
            });
        });

        // The card emits a url and never opens one. ONE place validates the
        // scheme, exactly as the caller card does: a popup the user did not
        // explicitly ask to navigate must never be able to launch a local
        // handler.
        connect(m_personCard, &PersonCardPopup::openRequested, this,
                [](const QUrl &url) {
            if (url.scheme() == QLatin1String("http")
                || url.scheme() == QLatin1String("https"))
                QDesktopServices::openUrl(url);
        });

        // Wired exactly once and never torn down: it outlives any single card,
        // and re-connecting per open would stack a duplicate slot per click.
        if (m_cti && !m_personCardWiredToCti) {
            m_personCardWiredToCti = true;
            connect(m_cti, &CtiService::personCardReady, this,
                    [this](const QString &id, const InfoCardBody::CardData &card) {
                // A reply for someone the user has since navigated away from
                // must not paint onto whoever is on screen now.
                if (m_personCard && m_personCard->actorId() == id)
                    m_personCard->setCard(card);
            });
        }
    }

    m_personCard->setTheme(m_themeId);
    m_personCard->showForPerson(actorId, actorName, anchorGlobal);

    if (m_conversations) {
        m_personCard->setPresence(m_conversations->userStatusForUserId(actorId),
                                  m_conversations->userStatusMessageForUserId(actorId));
    }
}

ImageViewerDialog *MainWindow::ensureImageViewer()
{
    if (!m_imageViewer) {
        m_imageViewer = new ImageViewerDialog(m_api, m_imageClipboard, nullptr);
        // The viewer holds a preview render, never the original file,
        // so its "Save as…" asks the model to fetch the real bytes.
        connect(m_imageViewer, &ImageViewerDialog::saveOriginalRequested,
                this, [this](int id, const QString &name, const QString &dest) {
            m_messages->saveFileAs(id, name, dest);
        });
        connect(m_imageViewer, &ImageViewerDialog::copyAnnouncement,
                this, &MainWindow::showToast);
    }
    return m_imageViewer;
}

// A person's or a group's picture at full size. The id comes from the server and goes
// into a request path that carries the user's own credentials, so the path is built by
// core/AvatarPaths.h, which refuses an id that could not name the thing (a bot's
// "bots/..." actor id, a slash, a token that is not Talk's own).
void MainWindow::showPicture(bool isRoom, const QString &id, const QString &title)
{
    const QString path = isRoom
        ? talq::avatarpaths::roomPath(id, QDateTime::currentSecsSinceEpoch())
        : talq::avatarpaths::userPath(id);
    if (path.isEmpty())
        return;
    // An application-modal dialog (the conversation info) blocks every window that is not
    // its child, and a person's card opened from its member list is exactly such a child
    // (showPersonCard parents it there for the same reason). The shared viewer is a
    // top-level of its own, so a picture asked for from inside the dialog would open in a
    // window that ignores every click. Open it as a child of the modal dialog instead; it
    // goes away with it.
    if (QWidget *modal = QApplication::activeModalWidget()) {
        auto *v = new ImageViewerDialog(m_api, m_imageClipboard, modal);
        v->setAttribute(Qt::WA_DeleteOnClose);
        connect(v, &ImageViewerDialog::copyAnnouncement, this, &MainWindow::showToast);
        v->showPicture(title, path);
        v->show();
        v->raise();
        v->activateWindow();
        return;
    }
    ImageViewerDialog *viewer = ensureImageViewer();
    viewer->showPicture(title, path);
    viewer->show();
    viewer->raise();
    viewer->activateWindow();
}

// The chat's own avatar cache holds a hard 36x36 circle crop with no
// devicePixelRatio, so reusing it at 56px looks soft. This is the same
// endpoint at a size worth showing.
void MainWindow::fetchPersonCardAvatar(const QString &actorId)
{
    if (actorId.isEmpty() || !m_api)
        return;
    auto *reply = m_api->getAbsoluteUrl("/index.php/avatar/" + actorId + "/128");
    connect(reply, &QNetworkReply::finished, this, [this, reply, actorId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError)
            return;   // the card keeps its initials fallback
        QImage img;
        if (!img.loadFromData(reply->readAll()))
            return;
        // Same guard as the card payload: a slow avatar for the previous
        // person must not land on the current one.
        if (!m_personCard || m_personCard->actorId() != actorId)
            return;
        m_personCard->setAvatar(QPixmap::fromImage(PainterTheme::cropToCircle(img, 56)));
    });
}

void MainWindow::loadProfileAvatar(QLabel *avatarLabel)
{
    auto *reply = m_api->getAbsoluteUrl("/index.php/avatar/" + m_auth->userId() + "/64");
    connect(reply, &QNetworkReply::finished, this, [this, reply, avatarLabel, slot = m_auth->slot()]() {
        reply->deleteLater();
        if (slot != m_auth->slot()) return;     // another account came on screen meanwhile
        if (reply->error() != QNetworkReply::NoError) {
            int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            qWarning() << "loadProfileAvatar: HTTP" << status << reply->errorString();
            return;
        }
        QImage img;
        if (!img.loadFromData(reply->readAll())) {
            qWarning() << "loadProfileAvatar: failed to decode avatar payload";
            return;
        }
        const QPixmap circle = QPixmap::fromImage(PainterTheme::cropToCircle(img, 36));
        m_ownPictures.insert(slot, circle);
        avatarLabel->setPixmap(circle);
        avatarLabel->setStyleSheet("");
    });
}

void MainWindow::openStatusPopover()
{
    if (!m_statusPopover) {
        m_statusPopover = new StatusPopover(m_userStatus, this);
        m_statusPopover->addCommand(tr("Home screen"), true, [this]() { emit m_sidebar->homeRequested(); });
        m_statusPopover->addCommand(tr("Change theme") + QStringLiteral("   Ctrl+D"), false,
                                    [this]() { applyThemeId(PainterTheme::cycle(m_themeId)); });
        m_statusPopover->addCommand(tr("Add an account…"), true,
                                    [this]() { QTimer::singleShot(0, this, &MainWindow::addAccount); });
    }
    if (m_stripOn) {
        m_statusPopover->popupNear(QRect(m_profileAvatarLabel->mapToGlobal(QPoint(0, 0)), m_profileAvatarLabel->size()));
    } else if (m_profileBar) {
        const QRect anchor(m_profileBar->mapToGlobal(QPoint(0, 0)),
                           m_profileBar->size());
        m_statusPopover->popupNear(anchor);
    } else {
        m_statusPopover->show();
    }
}

void MainWindow::refreshStatusIndicator()
{
    if (!m_statusDot || !m_statusPill) return;

    const auto s = m_userStatus->status();
    const QColor c = UserStatusManager::colorFor(s);
    m_statusDot->setColor(c);

    // Offline is nothing a user can choose: it only means the server has not told us yet.
    QString text = s == UserStatusManager::Status::Offline ? QStringLiteral("…") : UserStatusManager::label(s);
    const QString msg = m_userStatus->message();
    const QString icon = m_userStatus->icon();
    if (!msg.isEmpty())
        text = (icon.isEmpty() ? QString() : icon + QLatin1Char(' ')) + msg;

    PainterTheme th(m_themeId, m_fontScale);
    const QString sheet = QStringLiteral(
        "#sbStatusPill { color:%1; background:transparent; border:none;"
        " text-align:left; padding:0; font-size:11px; }"
        "#sbStatusPill:hover { color:%2; }")
        .arg(c.name(), th.textPrimary.name(QColor::HexRgb));
    if (sheet != m_statusPill->styleSheet()) m_statusPill->setStyleSheet(sheet);

    // As much of it as there is room for; the arrow goes first. All of it is in the tooltip.
    m_statusPill->ensurePolished();
    const QFontMetrics fm = m_statusPill->fontMetrics();
    const QString disc = QStringLiteral("● "), arrow = QStringLiteral("  ▾");
    const int room = m_identityCol->width() - 2 - fm.horizontalAdvance(disc);
    const bool whole = fm.horizontalAdvance(text + arrow) <= room;
    m_statusPill->setText(disc + (whole ? text + arrow : fm.elidedText(text, Qt::ElideRight, room)));
    m_statusPill->setToolTip((whole ? QString() : text.toHtmlEscaped() + QStringLiteral("<br>"))
                             + tr("Your status, home screen and theme"));
}

void MainWindow::moveEvent(QMoveEvent *)
{
    m_saveGeometryTimer.start();
}

void MainWindow::resizeEvent(QResizeEvent *e)
{
    QMainWindow::resizeEvent(e);
    m_saveGeometryTimer.start();
    // After the layout has given the splitter its new width.
    if (!m_topicViewPending) {
        m_topicViewPending = true;
        QTimer::singleShot(0, this, [this]() {
            m_topicViewPending = false;
            placeAccounts();
            applyTopicView();
        });
    }
}

// Every "Update:" line goes to talq_debug.log AND to talq_update.log, which is
// never truncated at startup (UpdateLog.h): the debug log of the session that
// performs an update is the one most at risk of being lost. `fileLine`, when
// given, is what the update log gets instead: that file is kept for months, so
// it is never given room tokens or file names.
static void logUpdateLine(const QString &line, const QString &fileLine = QString())
{
    qInfo().noquote() << line;
    talq::updatelog::note(fileLine.isEmpty() ? line : fileLine);
}

void MainWindow::onUpdateReadyToLaunch(const QString &installerPath)
{
    m_pendingInstallerPath = installerPath;
    logUpdateLine(QStringLiteral("Update: installer downloaded: ") + installerPath);
    // What kind of install this is, decided once, here. Nothing later re-reads
    // updates/autoInstall to reclassify it (UpdateInstallGatePolicy.h). A
    // download that replaced a waiting install -- the re-download after a
    // failed launch, or a newer version -- keeps what that install was: an
    // Install now stays explicit, an automatic one stays automatic.
    const talq::InstallRequest landed = talq::installWhenDownloadLands(
        m_userWantsImmediateInstall,
        QSettings().value(QStringLiteral("updates/autoInstall"), true).toBool(),
        m_autoInstallCancelledForSession,
        m_replacedInstall);
    m_replacedInstall = talq::InstallRequest{};
    m_installKind = landed.kind;
    // 0.53.2 — a fresh download is AUTOMATIC by default. The explicit flag is
    // set from this landing alone (Update now, or an explicit install carried
    // across a re-download), so a stale flag from a prior failed/abandoned
    // explicit install cannot make this auto-install skip the grace.
    m_explicitInstallRequested = landed.explicitRequest;
    m_installWaitingForCall = false;
    // A re-landed download must not inherit a grace wait, or a countdown, that
    // belonged to the previous installer.
    m_postCallGraceTimer.stop();
    if (m_installKind != talq::InstallKind::Automatic) {
        m_autoInstallActive = false;
        m_autoInstallTick.stop();
    }
    m_updateProgress->hide();

    // 0.52.14 \u2014 the user clicked "Update now": skip the idle countdown and install
    // immediately. maybeLaunchPendingInstaller still defers if a call is active
    // (and re-runs on callStateChanged), so this can't drop a live call.
    if (m_userWantsImmediateInstall) {
        m_userWantsImmediateInstall = false;
        m_updateNowChecking = false;
        // 0.53.2 \u2014 manual "Update now": explicit, so the post-call grace is skipped
        // (installWhenDownloadLands has already set the flag).
        m_updateLabel->setText(tr("Update downloaded \u2014 installing\u2026"));
        m_updateInstallBtn->hide();
        m_updateLaterBtn->hide();
        m_updateWhatsNewBtn->hide();
        maybeLaunchPendingInstaller();
        return;
    }

    // 0.41.0 \u2014 when auto-install-on-idle is enabled (default ON), stage
    // the install behind the idle gate instead of immediately quitting
    // the app. The user keeps a visible "Cancel auto-install" escape
    // hatch and an "Install now" override. Active calls and the post-call
    // grace / unsent work / mid-upload are hard-gated by the countdown
    // (talq::autoInstallBlocked); user activity (mouse/keyboard)
    // resets the countdown via GetLastInputInfo.
    if (m_installKind == talq::InstallKind::Automatic) {
        startAutoInstallCountdown();
        return;
    }

    // Auto-install disabled (or cancelled for this session), or an install the
    // user had already accepted before it was downloaded again \u2014 original
    // immediate-relaunch path.
    m_updateLabel->setText(tr("Update downloaded \u2014 relaunching\u2026"));
    m_updateInstallBtn->hide();
    m_updateLaterBtn->hide();
    m_updateWhatsNewBtn->hide();
    maybeLaunchPendingInstaller();
}

// The mouse buttons Windows says are down right now, as a mask (Qt's order: left 1, right 2,
// middle 4, back 8, forward 16), or -1 where the OS cannot be asked. The PHYSICAL state, so a
// swapped-button setup needs no mapping: the install gate asks only whether any is down.
static int osMouseButtonsDown()
{
#ifdef Q_OS_WIN
    int buttons = 0;
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) buttons |= 1;
    if (GetAsyncKeyState(VK_RBUTTON) & 0x8000) buttons |= 2;
    if (GetAsyncKeyState(VK_MBUTTON) & 0x8000) buttons |= 4;
    if (GetAsyncKeyState(VK_XBUTTON1) & 0x8000) buttons |= 8;    // Qt: Back
    if (GetAsyncKeyState(VK_XBUTTON2) & 0x8000) buttons |= 16;   // Qt: Forward
    return buttons;
#else
    return -1;
#endif
}

void MainWindow::noteInstallGateChange(const talq::InstallGateInputs &gates)
{
    const QString note = QString::fromStdString(talq::closedGateNames(gates, kPostCallInstallGraceMs));
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Since when each thing has held the install (the open box, a draft, what is staged, the file
    // uploading now): installGateInputs tracks them on every tick, before this, so the line can say
    // "for N min" for each.
    const auto heldFor = [this, now](const QString &key) {
        const qint64 ms = talq::heldForMs(m_installHoldSince, key, now);
        return ms < 0 ? QString() : QStringLiteral(", for %1").arg(talq::holdAgeText(ms));
    };
    constexpr qint64 kHeartbeatMs = 10 * 60 * 1000;   // a hold that lasts is re-stated, so the log
                                                      // still says why if the process dies mid-hold
    if (note == m_lastInstallGateNote
        && !(note.size() && now - m_lastInstallGateLogMs >= kHeartbeatMs))
        return;
    if (note.isEmpty()) {
        logUpdateLine(QStringLiteral("Update: auto-install no longer held (was held by %1 for %2 s in all)")
                          .arg(m_lastInstallGateNote,
                               QString::number((now - m_installHeldSinceMs) / 1000)));
    } else {
        // Say WHAT inside the coarse gates -- which room, which file, how long; never a message's
        // text -- and for the mouse gate both views of the buttons. The gate holds only while Qt
        // AND Windows say one is down (Qt alone sticks when the release lands outside TalQ's
        // windows).
        QStringList detail;
        if (gates.unsentText) {
            if (m_composer && talq::isUnsentText(m_composer->currentText()))
                detail << QStringLiteral("open composer has text (room %1%2)")
                              .arg(m_activeConvToken, heldFor(QStringLiteral("text:") + m_activeConvToken));
            const QStringList draftRooms =
                talq::roomsWithUnsentDrafts(m_composerDrafts, m_activeConvToken);
            if (!draftRooms.isEmpty()) {
                QStringList drafts;
                for (const QString &room : draftRooms) {
                    const QString since = heldFor(QStringLiteral("text:") + room);
                    drafts << (since.isEmpty() ? room
                                               : QStringLiteral("%1 (%2)").arg(room, since.mid(2)));
                }
                detail << QStringLiteral("draft in %1 other conversation(s): %2")
                              .arg(QString::number(draftRooms.size()),
                                   talq::namedList(drafts, QStringLiteral(", ")));
            }
            const QString outbox = talq::describeOutboxHold(outboxForInstallGate(), now);
            if (!outbox.isEmpty())
                detail << outbox;
        }
        if (gates.attachmentStaged && m_composer)
            detail << QStringLiteral("staged in the composer: %1 (open room %2%3)")
                          .arg(m_composer->stagedAttachmentForLog(), m_activeConvToken,
                               heldFor(QStringLiteral("staged:") + m_activeConvToken));
        if (gates.voiceRecording && m_recorder)
            detail << QStringLiteral("voice message recording for %1 (room %2)")
                          .arg(talq::holdAgeText(m_recorder->elapsedMs()), m_voiceStart.token);
        if (gates.uploadInProgress && m_messages) {
            const QString upload = talq::describeUploadHold(
                m_messages->uploadFileName(), m_messages->uploadProgress(),
                m_messages->uploadBatchIndex(), m_messages->uploadBatchTotal(),
                m_messages->queuedUploadCount(),
                talq::heldForMs(m_installHoldSince,
                                QStringLiteral("upload:") + m_messages->uploadHoldId(), now),
                m_messages->uploadRoom());
            if (!upload.isEmpty())
                detail << upload;
        }
        if (gates.mouseButtonHeld) {
            const int osButtons = osMouseButtonsDown();
            detail << QStringLiteral("qt buttons=%1, windows buttons=%2%3")
                          .arg(int(QApplication::mouseButtons()))
                          .arg(osButtons >= 0 ? QString::number(osButtons) : QStringLiteral("n/a"))
                          .arg(m_buttonHeldBySynthesizedPress ? QStringLiteral(" (touch or pen)") : QString());
        }
        if (!gates.callActive && talq::withinPostCallGrace(gates, kPostCallInstallGraceMs))
            detail << QStringLiteral("grace left %1 s")
                          .arg(talq::postCallGraceRemainingMs(gates, kPostCallInstallGraceMs) / 1000);
        // The detail names rooms and files: the debug log only. The update log
        // gets the gate names and how long.
        const QString head = QStringLiteral("Update: auto-install held by ") + note;
        const QString stillHeld = note == m_lastInstallGateNote
            ? QStringLiteral(" -- still held after %1 min").arg((now - m_installHeldSinceMs) / 60000)
            : QString();
        const QString withDetail = detail.isEmpty()
            ? QString()
            : QStringLiteral(" (%1)").arg(detail.join(QStringLiteral("; ")));
        logUpdateLine(head + withDetail + stillHeld, head + stillHeld);
    }
    if (note != m_lastInstallGateNote) m_lastInstallGateChangeMs = now;
    if (m_lastInstallGateNote.isEmpty() && !note.isEmpty()) m_installHeldSinceMs = now;   // the hold begins
    m_lastInstallGateNote = note;
    m_lastInstallGateLogMs = now;
}

static int autoInstallIdleMinutes()
{
    return qBound(1,
        QSettings().value(QStringLiteral("updates/autoInstallIdleMinutes"), 5).toInt(),
        60);
}

void MainWindow::onUpdateAutoInstallTick()
{
    // Only an automatic install counts down. Anything else reaching here (an
    // explicit request, a cancel) has already taken the install over.
    if (!m_autoInstallActive || m_pendingInstallerPath.isEmpty()
        || m_installKind != talq::InstallKind::Automatic) {
        m_autoInstallActive = false;
        m_autoInstallTick.stop();
        return;
    }

    // 0.40.8 \u2014 banner-visibility constants. While the user is actively
    // interacting with TalQ the banner is HIDDEN entirely (not just
    // relabeled "paused..."). It returns only after a short "preview"
    // idle window, or during the final-minute countdown. This keeps a
    // non-urgent update prompt from sitting above the chat all day.
    constexpr qint64 kPreviewIdleMs = 30 * 1000;   // 30 s of inactivity
    constexpr qint64 kCountdownMs   = talq::kAutoInstallFinalCountdownMs;   // last-60 s window

    // Any held mouse button counts as active input even though
    // GetLastInputInfo only tracks events (presses, releases,
    // movement) \u2014 a slow drag-resize / drag-select / drag-to-scroll
    // keeps the cursor still for minutes while the idle counter climbs.
    // The full list, including the post-call grace, a staged file and a
    // voice recording, is talq::autoInstallBlocked.
    const talq::InstallGateInputs gates = installGateInputs();
    const bool blocked = talq::autoInstallBlocked(gates, kPostCallInstallGraceMs);
    noteInstallGateChange(gates);

    const int idleWaitMin = autoInstallIdleMinutes();
    const qint64 idleWaitMs = qint64(idleWaitMin) * 60 * 1000;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

    if (blocked) {
        // User is mid-something \u2014 fully hide the banner; the next tick
        // will re-evaluate.
        // 0.52.12 \u2014 and RESET the idle anchor while blocked (above all, during
        // an active CALL / screen-share). A call generates no TalQ INPUT events,
        // so the idle counter would otherwise climb past idleWaitMs while you talk;
        // then the instant the call dropped to Idle the gate unblocked and the
        // install fired IMMEDIATELY, restarting the app out from under the user and
        // killing the call (Kalin, live). Resetting here forces the update to wait
        // the full idle window AFTER the call/activity ends, never the moment it drops.
        //
        // Except while the post-call grace is the ONLY block: the call is over and
        // the user may well be idle, so resetting there made the install wait the
        // grace plus the whole idle window after every call. The countdown's anchor
        // is moved instead, far enough that its final minute still shows in full
        // once the grace runs out (talq::countdownReadyAtAfterGrace).
        if (talq::blockedOnlyByPostCallGrace(gates, kPostCallInstallGraceMs))
            m_autoInstallReadyAtMs = talq::countdownReadyAtAfterGrace(
                m_autoInstallReadyAtMs,
                nowMs + talq::postCallGraceRemainingMs(gates, kPostCallInstallGraceMs),
                idleWaitMs, kCountdownMs);
        else
            m_lastTalqInputMs = nowMs;
        // The banner is hidden, but opening a conversation or Home re-shows it
        // for a moment; say what an automatic install actually waits for. (It
        // does NOT start when the call ends: that text belongs to an install
        // the user accepted.)
        if (gates.callActive || talq::withinPostCallGrace(gates, kPostCallInstallGraceMs))
            m_updateLabel->setText(
                tr("<b>Update ready.</b> It will install a few minutes after "
                   "your call, once you are idle."));
        else
            m_updateLabel->setText(
                tr("<b>Update ready.</b> Will auto-install when you've been "
                   "idle for %n minute(s).", "", idleWaitMin));
        if (m_updateBanner) m_updateBanner->hide();
        return;
    }

    // 0.40.16 — idle is measured AGAINST TalQ INPUT, not system input.
    // The previous GetLastInputInfo gate reset the countdown any time
    // the user touched the keyboard or mouse anywhere on the desktop,
    // even in another app. Per user intent, only input that actually
    // reaches TalQ (m_lastTalqInputMs, set by eventFilter) should reset.
    //
    // Clamp the effective idle to ms-since-download-ready so the
    // countdown always runs at least once. Without this, a user who
    // was already idle while the download streamed would skip the
    // visible "Installing in M:SS…" banner entirely. (The same anchor is
    // what the post-call grace moves, above.)
    const qint64 idleMs =
        talq::countdownIdleMs(nowMs, m_lastTalqInputMs, m_autoInstallReadyAtMs);

    const qint64 remainingMs = idleWaitMs - idleMs;
    const bool inCountdown   = (remainingMs <= kCountdownMs);

    // 0.40.16 \u2014 on FIRST entry into the final-minute countdown, fire a
    // tray/desktop notification too. If the user has TalQ minimised /
    // backgrounded the inline banner alone is invisible, so they'd
    // otherwise only ever see "Installing in\u2026" after they happened to
    // bring TalQ to focus. The notification gives them a real chance
    // to alt-tab over and cancel.
    if (inCountdown && !m_countdownNotified) {
        if (!m_notifications) {
            m_countdownNotified = true;
        } else {
            const int sec = int(qMax<qint64>(0, remainingMs) / 1000);
            const QString msg = sec >= 30
                ? tr("TalQ will install the new version in about a minute. "
                     "Open TalQ to cancel.")
                : tr("TalQ will install the new version in %1 s. "
                     "Open TalQ to cancel.").arg(sec);
            // Silent: TalQ is usually in the background when this fires, and
            // notify() chimes for an unfocused window, which made the warning
            // sound like a new message.
            // Spent only once it really went out: in Do Not Disturb it returns
            // false, and burning the one-shot on a warning nobody saw would leave
            // the in-window banner as the only cue. Left unspent, it shows if
            // DND ends before the install.
            if (m_notifications->notifySilently(tr("Update ready to install"), msg))
                m_countdownNotified = true;
        }
    }

    // Recent activity: hide the banner unless we're already in the
    // last-minute countdown (which the user MUST see to cancel).
    if (idleMs < kPreviewIdleMs && !inCountdown) {
        if (m_updateBanner) m_updateBanner->hide();
        return;
    }

    // About to be visible \u2014 make sure the banner is back on-screen.
    if (m_updateBanner) {
        m_updateBanner->show();
        m_updateBanner->raise();
    }

    if (idleMs >= idleWaitMs) {
        // Idle window satisfied \u2014 kick the relaunch path. We don't
        // pre-set a "relaunching\u2026" label here: maybeLaunchPendingInstaller
        // re-checks the same gates, and if one has closed in between (a call
        // joined, text typed) it hands the install straight back to this
        // countdown, which restores the banner.
        m_autoInstallActive = false;
        m_autoInstallTick.stop();
        m_updateInstallBtn->hide();
        m_updateLaterBtn->hide();
        m_updateWhatsNewBtn->hide();
        maybeLaunchPendingInstaller();
        return;
    }

    if (inCountdown) {
        // Last minute \u2014 visible countdown.
        const int m = int(remainingMs / 60000);
        const int s = int((remainingMs % 60000) / 1000);
        m_updateLabel->setText(
            tr("<b>Installing in %1:%2\u2026</b> Touch the mouse or "
               "keyboard to cancel.")
                .arg(m, 2, 10, QLatin1Char('0'))
                .arg(s, 2, 10, QLatin1Char('0')));
    } else {
        m_updateLabel->setText(
            tr("<b>Update ready.</b> Will auto-install when you've been "
               "idle for %n minute(s).", "", idleWaitMin));
    }
}

QVector<talq::OutboxMessage> MainWindow::outboxForInstallGate() const
{
    QVector<talq::OutboxMessage> outbox = m_messages ? m_messages->outboxForInstallGate()
                                                     : QVector<talq::OutboxMessage>();
    if (m_conversations) {
        for (talq::OutboxMessage &m : outbox)
            m.roomListed = m_conversations->conversationForToken(m.roomToken, nullptr);
    }
    return outbox;
}

talq::InstallGateInputs MainWindow::installGateInputs()
{
    talq::InstallGateInputs in;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Every thing that holds the install, one key each, with the ceiling it has
    // (UpdateInstallGatePolicy.h, "Ceilings"). Keys only -- never a message's text. The
    // same keys give the hold line its "for N min" (noteInstallGateChange).
    struct HoldItem { QString key; talq::HoldKind kind; QString room; };
    QVector<HoldItem> items;
    QHash<QString, qint64> knownStart;
    // The open box and a draft are one key per room, so entering or leaving the room does not
    // restart its count.
    if (m_composer && talq::isUnsentText(m_composer->currentText()))
        items.append({QStringLiteral("text:") + m_activeConvToken, talq::HoldKind::Text, m_activeConvToken});
    // Drafts of the accounts not on screen are only in memory too.
    for (const auto &parked : std::as_const(m_parkedDrafts)) {
        for (const QString &room : talq::roomsWithUnsentDrafts(parked, QString()))
            items.append({QStringLiteral("text:") + room, talq::HoldKind::Text, room});
    }
    for (const QString &room : talq::roomsWithUnsentDrafts(m_composerDrafts, m_activeConvToken))
        items.append({QStringLiteral("text:") + room, talq::HoldKind::Text, room});
    // Sent text the server has not confirmed -- a given-up message too, whose bubble still offers
    // Retry and Discard. It is kept on disk across a restart, but a restart in the middle of an
    // attempt leaves its outcome unknown, and a kept message whose history check cannot prove it
    // absent comes back as a failed bubble instead of being sent.
    for (const talq::OutboxMessage &m : outboxForInstallGate()) {
        if (!talq::outboxMessageHoldsInstall(m))
            continue;
        const QString key = QStringLiteral("outbox:%1/%2").arg(m.roomToken).arg(m.tempId);
        items.append({key, talq::HoldKind::OutboxMessage, m.roomToken});
        knownStart.insert(key, m.sentAtMs);
    }
    if (m_recorder && m_recorder->isRecording()) {
        const QString key = QStringLiteral("voice:") + m_voiceStart.token;
        items.append({key, talq::HoldKind::VoiceRecording, m_voiceStart.token});
        knownStart.insert(key, now - qMax<qint64>(0, m_recorder->elapsedMs()));
    }
    // Between two files of a batch the progress is back at -1 for an instant: a queued file counts.
    if (m_messages) {
        const auto uploads = m_messages->uploadsForInstallGate();
        for (const auto &upload : uploads) {
            const QString key = QStringLiteral("upload:") + upload.id;
            items.append({key, talq::HoldKind::Upload, upload.room});
            knownStart.insert(key, upload.sinceMs);
        }
        if (uploads.isEmpty() && m_messages->uploadProgress() >= 0.0)   // never expected; holds as before
            items.append({QStringLiteral("upload:"), talq::HoldKind::Upload, m_messages->uploadRoom()});
    }
    QStringList keys;
    for (const HoldItem &item : items)
        keys << item.key;
    const bool staged = m_composer && m_composer->hasStagedAttachment();   // no ceiling; timed for the log
    if (staged)
        keys << QStringLiteral("staged:") + m_activeConvToken;
    talq::trackHoldItems(m_installHoldSince, keys, now, knownStart);
    talq::forgetReleasedHolds(m_installHoldReleased, keys);
    for (const HoldItem &item : items) {
        const talq::HoldCeilingCheck c =
            talq::checkHoldCeiling(m_installHoldSince, m_installHoldReleased, item.key, item.kind, now);
        if (c.announce)
            logUpdateLine(talq::holdReleasedLine(item.kind, c.heldMs, item.room),
                          talq::holdReleasedLine(item.kind, c.heldMs, QString()));
        if (!c.holds)
            continue;
        switch (item.kind) {
        case talq::HoldKind::Text:
        case talq::HoldKind::OutboxMessage:  in.unsentText = true; break;
        case talq::HoldKind::Upload:         in.uploadInProgress = true; break;
        case talq::HoldKind::VoiceRecording: in.voiceRecording = true; break;
        }
    }
    in.attachmentStaged = staged;
    in.kind = m_installKind;
    in.explicitRequest = m_explicitInstallRequested;
    in.waitingForCallToEnd = m_installWaitingForCall;
    in.callActive = m_callManager
        && (m_callManager->state() != CallManager::Idle || m_callManager->isScreenSharing());
    // A clock stepping backwards reads as "the call just ended" -- the safe side.
    in.msSinceLastCall = m_lastCallActiveMs > 0
        ? qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - m_lastCallActiveMs)
        : -1;
    // Qt's own view sticks when a press inside TalQ is released outside its windows, which held
    // an automatic install for 35 minutes: Windows may clear that hold, never add one (its state
    // is desktop-wide, and a click in another application is not input to TalQ).
    // A press made from a finger or the pen (#46) is judged by Qt alone (-1 = "Windows cannot be asked"):
    // whether Windows reports a held touch or pen contact as a button is not known, and a clear here would
    // let an install start under a finger resting on a scrollbar. Touch and pen events keep their implicit
    // grab, so their release comes back to TalQ and does not leave Qt's view stuck.
    in.mouseButtonHeld = talq::mouseButtonHeldNow(QApplication::mouseButtons() != Qt::NoButton,
                                                  m_buttonHeldBySynthesizedPress ? -1 : osMouseButtonsDown())
        // Watching a video is using TalQ with the hands off the mouse: no restart in the middle.
        || (m_video && m_video->wantsToPlay());
    return in;
}

void MainWindow::startAutoInstallCountdown()
{
    // Hold ages are only kept while an install waits (installGateInputs). What was tracked before
    // this start may be stale -- a draft sent and typed again since would inherit the old start and
    // be let go at once -- so the counts begin again; outbox messages, uploads and a recording keep
    // their own start and get it back on the first tick.
    m_installHoldSince.clear();
    m_installHoldReleased.clear();
    m_autoInstallActive = true;
    m_countdownNotified = false;
    logUpdateLine(QStringLiteral("Update: auto-install countdown started -- installs after %1 min"
                                 " with no input to TalQ and no gate closed")
                      .arg(autoInstallIdleMinutes()));
    // Anchor the wait window to the moment the countdown (re)starts. A user who
    // was passively watching the download -- or sat idle through whatever had
    // stopped the countdown -- for longer than the configured idle threshold
    // would otherwise see the idle counter already past the gate on the first
    // tick and the install would fire with no visible countdown.
    m_autoInstallReadyAtMs = QDateTime::currentMSecsSinceEpoch();
    m_updateBannerActive = true;
    m_updateBanner->show();
    m_updateBanner->raise();
    m_updateLabel->setText(
        tr("<b>Update ready.</b> Will auto-install when you've been "
           "idle for %n minute(s).", "", autoInstallIdleMinutes()));
    m_updateProgress->hide();
    m_updateInstallBtn->setText(tr("Install now"));
    m_updateInstallBtn->show();
    m_updateLaterBtn->setText(tr("Cancel auto-install"));
    m_updateLaterBtn->show();
    m_updateWhatsNewBtn->hide();
    m_autoInstallTick.setInterval(1000);   // 1 s so the visible MM:SS countdown ticks once a second
    m_autoInstallTick.setSingleShot(false);
    if (!m_autoInstallTick.isActive()) m_autoInstallTick.start();
    onUpdateAutoInstallTick();   // paint the banner immediately
}

void MainWindow::resumeAutoInstallCountdown()
{
    if (m_pendingInstallerPath.isEmpty()
        || m_installKind != talq::InstallKind::Automatic)
        return;
    m_postCallGraceTimer.stop();
    m_installWaitingForCall = false;
    // Already counting down: leave the wait, the banner and the one-minute
    // notification exactly as they are.
    if (m_autoInstallActive && m_autoInstallTick.isActive())
        return;
    // The tick stopped itself before trying to launch and hid the banner
    // buttons; restore everything the countdown had, not just the timer.
    startAutoInstallCountdown();
}

void MainWindow::replaceWaitingInstaller()
{
    // What the waiting install was travels to the download that replaces it
    // (talq::installWhenDownloadLands). The installer itself is deleted --
    // when no download follows (a cancelled install replaced by a newer
    // version), nothing else would sweep it out of the temp directory, where
    // stale installers draw AV alerts (the session sweep, InstallerSweep.h,
    // takes only versions up to the running one) -- and with it goes everything that
    // could still start it: the countdown, the post-call grace, a launch
    // deferred by a call.
    m_replacedInstall = talq::InstallRequest{m_installKind, m_explicitInstallRequested};
    QFile::remove(m_pendingInstallerPath);
    m_pendingInstallerPath.clear();
    m_installKind = talq::InstallKind::None;
    m_explicitInstallRequested = false;
    m_installWaitingForCall = false;
    m_autoInstallActive = false;
    m_autoInstallTick.stop();
    m_postCallGraceTimer.stop();
}

void MainWindow::stashComposerDraftOnLeave()
{
    if (!m_composer) return;
    // ⚠ An edit buffer is NOT a draft. While the editing bar is up the
    // composer holds the original text of a specific message in the room
    // being left, bound to m_editingMessageId — so saving it as that room's
    // draft would hand the user someone's existing message back as unsent
    // text, and carrying the id across would apply the NEXT room's text to
    // a message in the previous one. Not saving is not enough: the room's
    // entry is REMOVED, because any entry left behind keeps blocking the
    // automatic install.
    //
    // A reply is different: the reply bar keeps whatever the user had typed
    // (often a draft restored a moment ago) and they type on, so that text is
    // theirs and is kept as the room's plain draft. Only the binding to the
    // message goes -- carried across, it would send the next room's text as a
    // reply to a message in this one.
    //
    // Edit and reply state leaking across a conversation switch predates
    // drafts (nothing here ever cleared either), but swapping the composer
    // text underneath a live editing bar would turn a latent bug into a
    // reliable one. Drop both at the boundary. See talq::stashDraftOnLeave.
    const talq::ComposerBinding binding =
        m_editingMessageId != 0 ? talq::ComposerBinding::Edit
        : m_replyToId != 0      ? talq::ComposerBinding::Reply
                                : talq::ComposerBinding::None;
    talq::stashDraftOnLeave(m_composerDrafts, m_activeConvToken,
                            m_composer->currentText(), binding);
    m_editingMessageId = 0;
    m_replyToId = 0;
    m_composer->hideEditingBar();
    m_composer->hideReplyBar();
}

QSet<QString> MainWindow::listedConversationTokens() const
{
    QSet<QString> tokens;
    if (!m_conversations) return tokens;
    const int count = m_conversations->rowCount();
    tokens.reserve(count);
    for (int i = 0; i < count; ++i)
        tokens.insert(m_conversations->tokenAt(i));
    return tokens;
}

void MainWindow::maybeLaunchPendingInstaller()
{
    if (m_pendingInstallerPath.isEmpty()) return;
    // Every pass decides afresh; a grace wait that still applies is re-armed
    // below. This is also what stops the timer on a launch.
    m_postCallGraceTimer.stop();

    const talq::InstallGateInputs gates = installGateInputs();
    switch (talq::beforeLaunch(gates, kPostCallInstallGraceMs)) {
    case talq::LaunchDecision::Hold:
        // A cancelled auto-install: only an explicit Install now / Update now
        // (which re-classify it first) may start it.
        return;
    case talq::LaunchDecision::ResumeAutoCountdown:
        // Automatic install, but a gate closed since the countdown's last check:
        // a call, the post-call grace, unsent work, an upload. The countdown
        // hides the banner and waits the full idle window again once it clears.
        resumeAutoInstallCountdown();
        return;
    case talq::LaunchDecision::WaitForCall:
        // Only an install the user accepted gets here, so the promise holds.
        m_lastCallActiveMs = QDateTime::currentMSecsSinceEpoch();
        m_updateLabel->setText(
            tr("You\u2019re in a call \u2014 update will start when the call ends."));
        m_installWaitingForCall = true;   // retried on callStateChanged
        return;
    case talq::LaunchDecision::WaitForPostCallGrace:
        // 0.53.2 \u2014 POST-CALL GRACE: never restart the instant a call ends. A brief
        // Idle gap between back-to-back calls (or right after hangup) must not kill
        // an active session. Wait kPostCallInstallGraceMs of NO call before
        // installing; a new call refreshes m_lastCallActiveMs and extends the grace.
        // An explicit Install/Update-now skips it. Automatic installs never get
        // here: their countdown treats the grace as a gate.
        m_updateLabel->setText(
            tr("Update will start a little after your call."));
        m_postCallGraceTimer.start(
            int(talq::postCallGraceRemainingMs(gates, kPostCallInstallGraceMs)) + 250);
        return;
    case talq::LaunchDecision::Launch:
        break;
    }

    const QStringList args{
        QStringLiteral("/VERYSILENT"),
        QStringLiteral("/SUPPRESSMSGBOXES"),
        QStringLiteral("/CLOSEAPPLICATIONS"),
        QStringLiteral("/RESTARTAPPLICATIONS"),
        QStringLiteral("/NORESTART"),
    };
    // The installer relaunches TalQ when it finishes. If TalQ is minimized or
    // in the tray now, the new version starts the same way (see the
    // constructor) instead of popping up over the user's work.
    logUpdateLine(QStringLiteral("Update: launching the installer (window %1)")
                      .arg(isMinimized() || !isVisible() ? QStringLiteral("minimized/hidden")
                                                         : QStringLiteral("visible")));
    m_settings.setValue(QStringLiteral("updates/relaunchMinimized"),
                        isMinimized() || !isVisible());
    m_settings.sync();
    // The installer closes TalQ with /CLOSEAPPLICATIONS, so nothing after this
    // point is guaranteed to run. A folder change is already on disk; this
    // retries one whose write failed.
    if (m_folders)
        m_folders->flush();
    bool ok = QProcess::startDetached(m_pendingInstallerPath, args);
    if (!ok) {
        m_settings.remove(QStringLiteral("updates/relaunchMinimized"));
        // Self-heal: the downloaded installer can't be launched. Most
        // common causes are AV quarantine, a stale file lock from an
        // interrupted prior run, or zero-byte from a truncated write.
        // Delete the cached file and re-download once - no user-visible
        // "manual install" path required. If THAT re-download also
        // produces an unlaunchable file, surface the failure (probably
        // an environment issue we can't paper over).
        // replaceWaitingInstaller deletes the cached file. The re-download is
        // the same install: it lands as what this one was (an Install now stays
        // explicit, an automatic install stays automatic even if auto-install
        // is switched off meanwhile), not re-derived from the settings of the
        // moment it lands.
        replaceWaitingInstaller();
        if (m_updateChecker && !m_updateRelaunchAttempted) {
            m_updateRelaunchAttempted = true;
            m_updateLabel->setText(
                tr("Installer was unavailable - re-downloading…"));
            m_updateProgress->setValue(0);
            m_updateProgress->show();
            m_updateChecker->retryDownload();
            return;
        }
        m_replacedInstall = talq::InstallRequest{};   // no re-download: nothing to carry
        m_updateLabel->setText(tr(
            "Auto-update failed twice. Try Retry, restart TalQ, or "
            "download the latest installer from the project's Releases "
            "page."));
        // Keep the install button visible as a manual retry escape -
        // a user who just whitelisted TalQ in AV (the most common cause
        // of repeated launch failures) can recover without restarting.
        m_updateInstallBtn->setText(tr("Retry"));
        m_updateInstallBtn->show();
        return;
    }
    // 0.53.2 — idempotency guard: the success path used to leave m_pendingInstallerPath
    // SET for the ~500 ms until quit(), so a converging grace-timer / idle-tick
    // re-entry could startDetached the silent installer a SECOND time (two
    // /VERYSILENT installers racing the same files). Clear it now (+ the explicit
    // flag) so any re-entry early-returns at the empty-path check up top.
    m_pendingInstallerPath.clear();
    m_installKind = talq::InstallKind::None;
    m_explicitInstallRequested = false;
    m_installWaitingForCall = false;
    m_autoInstallActive = false;
    m_autoInstallTick.stop();
    // Arm the force-exit watchdog AT THE AUTO-UPDATE TRIGGER (not just the tray-
    // Quit one — the 0.51.15 fix covered only that path). The downloaded
    // installer is already running with /CLOSEAPPLICATIONS; we now quit ourselves
    // so it can replace our locked files and restart us. But if a teardown step
    // wedges (the same swallowed-quit that 0.51.15 found) OR closeEvent's
    // minimize-on-close (0.51.12) blocks the installer's Restart-Manager close,
    // the old process keeps the files locked and the update silently never
    // installs (field: a box stuck on 0.51.17 with 0.52.x already on disk). The
    // watchdog guarantees this process is GONE within the grace window, so the
    // installer can always complete + restart. Armed at the trigger so a quit()
    // that never propagates can't bypass it.
    // Folder sync starts nothing from here on (D18): the installer closes TalQ.
    stopFolderSyncForQuit();
    talq::armShutdownWatchdog(6);
    QTimer::singleShot(500, qApp, &QApplication::quit);
}

// Play, pause or seek an audio attachment.
//
// The bytes have to be local before GStreamer can decode them, so the first
// click on a clip fetches it into the cache dir and starts playback when it
// lands; every later click is instant. The cache is keyed by fileId, which is
// the server's own immutable id for the file -- a name would collide the
// moment two rooms each hold a "voice-message.mp3".
//
// `onTrack`: the click was on the waveform at `fraction`. On the clip that is
// loaded that is a seek (and a paused clip plays on from there); on a card at
// rest it starts the clip from that point, as the Android card does.
void MainWindow::playAudioAttachment(int fileId, const QString &fileName,
                                     double fraction, bool onTrack)
{
    if (!m_audio || !m_messages || fileId <= 0)
        return;

    const bool isCurrent = m_audio->currentFileId() == fileId;

    if (isCurrent && onTrack) {
        m_audio->seekFraction(fraction);
        if (!m_audio->isPlaying())
            m_audio->togglePause();
        return;
    }
    if (isCurrent) {
        m_audio->togglePause();
        return;
    }
    const double start = onTrack ? fraction : -1.0;

    const auto cached = m_audioCache.constFind(fileId);
    if (cached != m_audioCache.constEnd() && QFileInfo::exists(*cached)) {
        m_audio->play(fileId, *cached, start);
        return;
    }

    if (m_audioFetching.contains(fileId)) {
        // A play fetch is already running: one click is enough.
        if (!m_audioQuietFetching.contains(fileId))
            return;
        // A voice card's waveform is fetching this clip: play when it lands.
        // That fetch is quiet and capped, so if it ends without the file the
        // ordinary download (which says why it failed) takes over.
        m_audioWaiters[fileId].append([this, fileId, fileName, start](const QString &path) {
            if (!path.isEmpty())
                m_audio->play(fileId, path, start);
            else
                playAudioAttachment(fileId, fileName, qMax(0.0, start), start >= 0.0);
        });
        return;
    }
    // One fetch at a time per file: a second click while the first is in
    // flight would start a second download writing the same path.
    m_audioFetching.insert(fileId);

    const QString dest = audioCachePath(fileId, fileName);
    QDir().mkpath(QFileInfo(dest).absolutePath());

    // Wait for THIS fetch to end, either way, then drop both handlers: saveFileAs
    // is shared with the image viewer, so a permanent handler here would try to
    // play whatever that saved next. The failure edge matters as much as the
    // success one: until m_audioFetching lets go of the id, every click on the clip
    // returns above, so a fetch that ended without the file (the model has already
    // said why) must clear it too, and the next click tries again. Both are
    // connected BEFORE the call, which can fail synchronously.
    struct FetchWait { QMetaObject::Connection saved, failed; };
    auto *wait = new FetchWait;
    const auto finish = [this, wait, fileId, slot = m_auth->slot()](const QString &path) {
        disconnect(wait->saved);
        disconnect(wait->failed);
        delete wait;
        if (slot == m_auth->slot()) finishAudioFetch(fileId, path);   // else the number is another file's now
    };
    wait->saved = connect(m_messages, &MessageListModel::fileSavedAs, this,
                          [this, finish, fileId, dest, start, slot = m_auth->slot()](const QString &savePath) {
        if (savePath != dest)
            return;                       // some other save finished first
        finish(savePath);
        if (slot == m_auth->slot()) m_audio->play(fileId, savePath, start);
    });
    wait->failed = connect(m_messages, &MessageListModel::fileSaveFailed, this,
                           [finish, dest](const QString &destPath) {
        if (destPath == dest)
            finish(QString());
    });

    m_messages->saveFileAs(fileId, fileName, dest);
}

// ─── Videos ─────────────────────────────────────────
//
// Streamed while it plays (VideoPlayer), in the message itself. The view is a child of the chat
// laid over the video's card: ChatPainter says where the card is and when it moves.

void MainWindow::setupVideo()
{
    m_video = new VideoPlayer(this);
    m_videoCard = new VideoSurface(m_video, VideoSurface::Place::Message, m_chatPainter);
    m_videoCard->hide();
    m_videoCard->setPassClicks([this](const QMouseEvent *e) {
        return m_chatPainter->selectionMode() || (e->modifiers() & Qt::ControlModifier);
    });
    connect(m_videoCard, &VideoSurface::expandRequested, this, [this]() { showVideoWindow(true); });
    connect(m_chatPainter, &ChatPainter::trackedCardMoved, this, &MainWindow::placeVideo);
    connect(m_video, &VideoPlayer::failed, this,
            [this](int fileId, const QString &fileName, bool network) {
        if (m_videoWindow) m_videoWindow->hide();
        placeVideo();
        if (network) {
            showToast(tr("The connection was lost. Click the video to try again."));
            return;
        }
        // A kind of video this computer cannot play here: as before, another app's turn.
        showToast(tr("This video can't be played here. Downloading it to open in another app."));
        m_messages->downloadFile(fileId, fileName);
    });
    m_video->setMayPlay([this]() { return !m_recorder || !m_recorder->isRecording(); });
    // One sound at a time, whichever way a voice message came to play (it may have been on its way).
    connect(m_audio, &AudioPlayer::changed, this, [this]() {
        if (m_audio->isPlaying() && m_video->wantsToPlay()) m_video->pause();
    });
    // Another conversation: the card is gone. A video in its own window plays on.
    connect(m_messages, &MessageListModel::conversationTokenChanged, this, [this]() {
        m_videoPending = 0;
        if (m_videoWindow && m_videoWindow->isVisible()) {
            m_videoMessage = 0;
            m_chatPainter->trackCard(0, 0);
        } else {
            m_video->stop();
            placeVideo();
        }
    });
}

// Signed out.
void MainWindow::endVideo()
{
    m_videoPending = 0;
    m_video->stop();
    if (m_videoWindow) m_videoWindow->hide();
    placeVideo();
}

void MainWindow::playVideo(int fileId, const QString &fileName, int messageId)
{
    if (fileId <= 0 || (m_videoPending != 0 && m_videoPending == messageId)) return;
    if (m_audio && m_audio->isPlaying()) m_audio->togglePause();
    if (m_videoWindow && m_videoWindow->isVisible()) m_videoWindow->hide();
    const bool same = m_video->isActive() && m_video->fileId() == fileId;
    m_videoMessage = messageId;
    m_chatPainter->trackCard(messageId, fileId);
    m_videoCard->setPoster(m_chatPainter->cachedPreview(fileId));
    const auto show = [this, fileId, messageId]() {
        if (m_chatPainter->videoCardRect(messageId, fileId).isEmpty()) showVideoWindow(false);
        else placeVideo();
    };
    if (same) {
        m_video->play();
        show();
    } else {
        m_video->stop();
        m_videoCard->hide();
        m_videoPending = messageId;
        const qint64 size = m_messages->fileSizeOf(fileId);
        m_messages->findFile(fileId, this, [this, fileId, fileName, messageId, size, show](const QString &path) {
            if (messageId != m_videoPending) return;     // another was clicked, or the room left
            m_videoPending = 0;
            if (path.isEmpty()) {
                m_messages->downloadFile(fileId, fileName);   // says why
                return;
            }
            const QPointer<ApiClient> api(m_api);
            m_video->open(fileId, fileName, size, [api, path](qint64 first, qint64 last) -> QNetworkReply * {
                return api ? api->getFilePart(path, first, last) : nullptr;
            });
            show();
        });
    }
}

// The view over the card: shown, moved and hidden with it.
void MainWindow::placeVideo()
{
    const bool inWindow = m_videoWindow && m_videoWindow->isVisible();
    qreal radius = 0;
    const QRectF card = m_videoMessage && m_video->isActive() && !inWindow
        ? m_chatPainter->videoCardRect(m_videoMessage, m_video->fileId(), &radius) : QRectF();
    const bool seen = card.intersects(QRectF(m_chatPainter->rect()));
    if (!seen) {
        // Scrolled away: it waits where it is.
        if (m_videoCard->isVisible() && m_video->isActive() && !inWindow) m_video->pause();
        m_videoCard->hide();
        if (!m_video->isActive() && m_videoPending == 0) {
            m_videoMessage = 0;
            m_chatPainter->trackCard(0, 0);
        }
        return;
    }
    m_videoCard->setGeometry(card.toRect());
    m_videoCard->setCornerRadius(radius);
    const QRectF jump = m_chatPainter->jumpButtonRect();
    m_videoCard->setHole(jump.intersects(card) ? jump.toAlignedRect().translated(-card.toRect().topLeft()) : QRect());
    m_videoCard->show();
}

void MainWindow::showVideoWindow(bool fullScreen)
{
    if (!m_videoWindow) {
        m_videoWindow = new VideoWindow(m_video);
        connect(m_videoWindow, &VideoWindow::closed, this, [this]() {
            // Back into its message, if that is still on screen; else it is over.
            if (m_videoMessage
                && m_chatPainter->videoCardRect(m_videoMessage, m_video->fileId())
                       .intersects(QRectF(m_chatPainter->rect()))) {
                placeVideo();
            } else {
                m_video->stop();
                placeVideo();
            }
        });
    }
    m_videoWindow->open(m_video->fileName(), m_chatPainter->cachedPreview(m_video->fileId()),
                        fullScreen, this);
    placeVideo();
}

QString MainWindow::audioCachePath(int fileId, const QString &fileName)
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
                        + QStringLiteral("/audio");
    // The id keeps the name unique; the suffix keeps the decoder's type guess
    // honest, since playbin's typefind is happier with a plausible extension.
    // It comes from the sender's file name, so only letters and digits are
    // kept (LocalFileName.h): "x.mp3:s" would name an NTFS stream, not a file.
    const QString suffix = talq::safeCacheSuffix(QFileInfo(fileName).suffix());
    return dir + QStringLiteral("/%1").arg(fileId)
           + (suffix.isEmpty() ? QString() : QLatin1Char('.') + suffix);
}

// A fetch of fileId ended: with the file at `path` (it joins the cache), or
// without it (empty). Everyone waiting is told, in the order they asked.
void MainWindow::finishAudioFetch(int fileId, const QString &path)
{
    m_audioFetching.remove(fileId);
    m_audioQuietFetching.remove(fileId);
    if (!path.isEmpty())
        m_audioCache.insert(fileId, path);
    const QVector<std::function<void(const QString &)>> waiters = m_audioWaiters.take(fileId);
    for (const auto &w : waiters)
        w(path);
}

// The voice card's fetch for its waveform. Through fetchFileBytes, which fails
// through its callback only (never the model's modal error box: a card that is
// merely on screen must not raise one), with a byte cap and a stall timeout.
// The bytes are written to the very path playback uses, so a play afterwards
// finds them in m_audioCache and downloads nothing.
void MainWindow::fetchAudioQuietly(int fileId, const QString &fileName, qint64 maxBytes,
                                   std::function<void(const QString &)> done)
{
    if (!m_messages || fileId <= 0) {
        done(QString());
        return;
    }
    const auto cached = m_audioCache.constFind(fileId);
    if (cached != m_audioCache.constEnd() && QFileInfo::exists(*cached)) {
        done(*cached);
        return;
    }
    // Any fetch of this clip already running (a play's or another card's):
    // wait for it rather than download the same bytes twice.
    if (m_audioFetching.contains(fileId)) {
        m_audioWaiters[fileId].append(std::move(done));
        return;
    }
    m_audioFetching.insert(fileId);
    m_audioQuietFetching.insert(fileId);
    m_audioWaiters[fileId].append(std::move(done));
    const QString dest = audioCachePath(fileId, fileName);
    m_messages->fetchFileBytes(fileId, maxBytes, this,
        [this, fileId, dest, slot = m_auth->slot()](const QByteArray &bytes, const QString &error) {
        if (slot != m_auth->slot()) return;     // the number is another file's now
        QString path;
        if (error.isEmpty() && !bytes.isEmpty() && QDir().mkpath(QFileInfo(dest).absolutePath())) {
            // Whole or not at all: the player must never open half a file.
            QSaveFile out(dest);
            if (out.open(QIODevice::WriteOnly) && out.write(bytes) == bytes.size() && out.commit())
                path = dest;
        }
        if (path.isEmpty())
            qInfo() << "Voice waveform: could not fetch file" << fileId
                    << (error.isEmpty() ? QStringLiteral("write failed") : error);
        finishAudioFetch(fileId, path);
    });
}

void MainWindow::scheduleReminder(int messageId, const QDateTime &when)
{
    const QString token = m_messages ? m_messages->conversationToken() : QString();
    if (token.isEmpty() || messageId <= 0 || !when.isValid()) return;
    m_api->setMessageReminder(token, messageId, when, this,
        [this, when](bool ok, int status, const QString &errorCode) {
            if (ok) {
                // Confirms the click the user just made, so DND still shows it.
                m_notifications->notifyFeedback(tr("Reminder set"),
                    tr("You'll be reminded at %1")
                        .arg(when.toString(QStringLiteral("ddd d MMM, HH:mm"))),
                    false, QString());
            } else {
                // Talk's code is mapped, never shown (TalkRefusalPolicy.h).
                QString why;
                switch (talq::classifyTalkRefusal(talq::TalkRequest::SetReminder, status,
                                                  errorCode.toStdString())) {
                case talq::TalkRefusal::NoConnection:
                    why = tr("TalQ could not reach the server."); break;
                case talq::TalkRefusal::MessageGone:
                    why = tr("That message is no longer there."); break;
                case talq::TalkRefusal::TooManyRequests:
                    why = tr("The server is limiting how many reminders can be set right now. "
                             "Try again later."); break;
                default:
                    why = tr("Nextcloud refused the reminder."); break;
                }
                QMessageBox::warning(this, tr("Reminder not set"), why);
            }
        });
}

QDateTime MainWindow::askReminderTime()
{
    QDialog dlg(this);
    dlg.setWindowTitle(tr("Remind me at\u2026"));
    PainterTheme th(m_themeId, m_fontScale);
    auto hx = [](const QColor &c){ return c.name(QColor::HexRgb); };
    dlg.setStyleSheet(QStringLiteral(
        "QDialog { background: %1; color: %2; }"
        "QLabel, QDateTimeEdit { color: %2; }"
        "QDateTimeEdit { background: %3; border: 1px solid %4;"
        " border-radius: 6px; padding: 6px 8px; font-size: 14px; }"
        "QPushButton { background: %5; color: %2; border: none;"
        " border-radius: 6px; padding: 6px 16px; }"
        "QPushButton:default { background: %6; color: %7; }"
    ).arg(hx(th.bgPrimary), hx(th.textPrimary), hx(th.bgSurface), hx(th.divider),
          hx(th.bgHover), hx(th.accent), hx(th.inkOn(th.accent))));
    auto *lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(16, 16, 16, 16);
    lay->setSpacing(12);
    lay->addWidget(new QLabel(tr("Pick a date and time:"), &dlg));

    auto *edit = new QDateTimeEdit(QDateTime::currentDateTime().addSecs(60 * 60), &dlg);
    edit->setCalendarPopup(true);
    edit->setDisplayFormat(QStringLiteral("ddd d MMM yyyy  HH:mm"));
    edit->setMinimumDateTime(QDateTime::currentDateTime().addSecs(60));
    lay->addWidget(edit);

    auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(box);

    if (dlg.exec() != QDialog::Accepted) return {};
    return edit->dateTime();
}

void MainWindow::openUpcomingReminders()
{
    auto *dlg = new UpcomingRemindersDialog(m_api, this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    connect(dlg, &UpcomingRemindersDialog::openConversationAt,
            this, [this](const QString &token, int messageId) {
        openConversation(token);
        if (m_chatPainter) m_chatPainter->scrollToMessage(messageId);
    });
    dlg->show();
}

// ═══════════════════════════════════════════════════════
// Talk 24 conversation tags
// ═══════════════════════════════════════════════════════

namespace {

// The server creates the built-in "Favourites"/"Other" tag rows lazily, on the
// user's FIRST GET /tags — and it stamps them with whatever locale that
// request happened to carry, then never updates them. A user who first opened
// Talk in a German browser gets "Favoriten" forever, including inside an
// English TalQ. So the two special tags are rendered from their TYPE here and
// the server-supplied name is deliberately ignored; only custom tags, which
// the user typed themselves, use it.
QString tagDisplayName(const talq::ConversationTag &t)
{
    if (t.isFavorites())
        return QCoreApplication::translate("MainWindow", "Favorites");
    if (t.isOther())
        return QCoreApplication::translate("MainWindow", "Other");
    return QString::fromStdString(t.name);
}

// Sidebar/filter id for a tag: the "!"-prefixed pseudo-ids for the two
// client-computed special sections, the real snowflake id for custom tags.
QString tagFilterIdFor(const talq::ConversationTag &t)
{
    if (t.isFavorites())
        return QStringLiteral("!favorites");
    if (t.isOther())
        return QStringLiteral("!other");
    return QString::fromStdString(t.id);
}

} // namespace

void MainWindow::refreshConversationTags()
{
    // Hard gate. On a pre-24 server the v4 /tags route does not exist, and the
    // 404 would be logged as a real error on every login.
    if (!m_auth || !m_auth->supportsConversationTags()) {
        m_tags.clear();
        // Release any saved CUSTOM tag filter before the menu goes away.
        // The filter id is restored from QSettings at startup, before
        // capabilities are known; rebuildTagFilterMenu() then renders no Tags
        // section at all when there are no tags, including no "No tag filter"
        // entry. Without this the user would be left with a sidebar filtered
        // to a tag the server knows nothing about — an empty conversation list
        // and no UI anywhere to clear it. Reachable two ways: connecting to a
        // pre-24 server, and the capabilities fetch exhausting its retries.
        // The "!" pseudo-filters (favourites / untagged) are computed purely
        // client-side, so they stay valid on any server and are left alone.
        const QString active = m_sidebar->tagFilter();
        if (!active.isEmpty() && !active.startsWith(QLatin1Char('!'))) {
            qInfo() << "tags: server does not support tags — clearing saved "
                       "tag filter" << active;
            applyTagFilter(QString(), QString());
        }
        rebuildTagFilterMenu();
        pushTagsToSidebar();   // clears the sidebar's sections too
        return;
    }
    m_api->fetchConversationTags([this](bool ok, const QJsonArray &data, int status) {
        if (!ok) {
            qWarning() << "tags: fetch failed (status" << status << ")";
            // Same trap as the no-capability path above: if we have no tag
            // list, the funnel menu renders no Tags section, so a saved custom
            // filter becomes unclearable and the sidebar stays empty. Only
            // release it when we genuinely hold no tags — a failed REFRESH
            // while an earlier list is still loaded must not throw away the
            // user's active filter.
            if (m_tags.isEmpty()) {
                const QString active = m_sidebar->tagFilter();
                if (!active.isEmpty() && !active.startsWith(QLatin1Char('!'))) {
                    qWarning() << "tags: no tag list available — clearing saved "
                                  "tag filter" << active << "so the sidebar is "
                                  "not stuck showing nothing";
                    applyTagFilter(QString(), QString());
                }
            }
            return;
        }
        m_tags.clear();
        for (const auto &v : data) {
            const QJsonObject o = v.toObject();
            talq::ConversationTag t;
            t.id        = o.value(QStringLiteral("id")).toString().toStdString();
            t.name      = o.value(QStringLiteral("name")).toString().toStdString();
            t.sortOrder = o.value(QStringLiteral("sortOrder")).toInt();
            t.collapsed = o.value(QStringLiteral("collapsed")).toBool();
            t.type      = o.value(QStringLiteral("type")).toString(
                              QStringLiteral("custom")).toStdString();
            if (!t.id.empty())
                m_tags.append(t);
        }
        // Server order is advisory; the special tags' fixed positions and a
        // deterministic tie-break are decided by talq::sortTags.
        std::vector<talq::ConversationTag> v(m_tags.begin(), m_tags.end());
        talq::sortTags(v);
        m_tags = QVector<talq::ConversationTag>(v.begin(), v.end());

        // A tag deleted on another device leaves a dangling filter id in
        // QSettings; without this the sidebar would show a permanently empty
        // list and the user could not get back to "All".
        const std::string active = m_sidebar->tagFilter().toStdString();
        if (!active.empty() && active.rfind("!", 0) != 0
            && !talq::tagFilterStillValid(v, active)) {
            qInfo() << "tags: active filter" << QString::fromStdString(active)
                    << "no longer exists — clearing";
            applyTagFilter(QString(), QString());
        }
        rebuildTagFilterMenu();
        pushTagsToSidebar();
    });
}

void MainWindow::pushTagsToSidebar()
{
    QVector<SidebarPainter::SidebarTag> out;
    out.reserve(m_tags.size());
    for (const talq::ConversationTag &t : m_tags) {
        SidebarPainter::SidebarTag s;
        s.id        = tagFilterIdFor(t);
        s.name      = tagDisplayName(t);
        s.collapsed = t.collapsed;
        out.append(s);
    }
    m_sidebar->setTags(out);
}

void MainWindow::applyTagFilter(const QString &tagId, const QString &displayName)
{
    m_sidebar->setTagFilter(tagId);
    m_sidebar->setTagFilterName(displayName);
    m_settings.beginGroup("Sidebar");
    m_settings.setValue("tagFilter", tagId);
    m_settings.setValue("tagFilterName", displayName);
    m_settings.endGroup();
}

void MainWindow::rebuildTagFilterMenu()
{
    if (!m_filterMenu)
        return;
    for (QAction *a : m_tagFilterActions) {
        m_filterMenu->removeAction(a);
        a->deleteLater();
    }
    m_tagFilterActions.clear();
    if (m_tags.isEmpty())
        return;   // pre-24 server, or the user has created no tags

    auto *section = m_filterMenu->addSection(tr("Tags"));
    m_tagFilterActions.append(section);

    auto *group = new QActionGroup(m_filterMenu);
    group->setExclusive(true);
    const QString active = m_sidebar->tagFilter();

    auto addTagAction = [&](const QString &id, const QString &label) {
        QAction *a = m_filterMenu->addAction(label);
        a->setCheckable(true);
        a->setChecked(id == active);
        group->addAction(a);
        connect(a, &QAction::triggered, this, [this, id, label]() {
            applyTagFilter(id, id.isEmpty() ? QString() : label);
            restyleChrome();
        });
        m_tagFilterActions.append(a);
    };

    addTagAction(QString(), tr("No tag filter"));
    for (const talq::ConversationTag &t : m_tags)
        addTagAction(tagFilterIdFor(t), tagDisplayName(t));

    // (Grouping by tag is no longer a checkbox here: it is the "Tags" choice of
    // the "Group by" submenu, which buildChatPage() builds once, outside this
    // function. Grouping is still independent of the filter above: the filter
    // narrows the list, the grouping splits whatever survives into sections.)

    QAction *manage = m_filterMenu->addAction(tr("Manage tags…"));
    connect(manage, &QAction::triggered, this, &MainWindow::openTagManager);
    m_tagFilterActions.append(manage);

    restyleChrome();   // the menu is themed there; new actions must match
}

// Rename/delete for the tags the user created. Deliberately a small modal
// rather than nested submenus: renaming needs a text prompt anyway, and
// deleting is destructive enough to deserve a confirmation that names the tag.
void MainWindow::openTagManager()
{
    QDialog dlg(this);
    dlg.setWindowTitle(tr("Manage tags"));
    dlg.setModal(true);
    dlg.resize(380, 420);

    auto *lay = new QVBoxLayout(&dlg);
    auto *hint = new QLabel(tr("Rename or remove the tags you created. "
                               "Favorites and Other are built in."), &dlg);
    hint->setWordWrap(true);
    hint->setProperty("role", "secondary");
    lay->addWidget(hint);

    auto *list = new QListWidget(&dlg);
    lay->addWidget(list, 1);

    auto reload = [this, list]() {
        list->clear();
        for (const talq::ConversationTag &t : m_tags) {
            if (!t.isCustom())
                continue;   // built-ins cannot be renamed or deleted (400 "type")
            auto *item = new QListWidgetItem(QString::fromStdString(t.name), list);
            item->setData(Qt::UserRole, QString::fromStdString(t.id));
        }
        if (list->count() == 0) {
            auto *empty = new QListWidgetItem(tr("No tags yet"), list);
            empty->setFlags(Qt::NoItemFlags);
        }
    };
    reload();

    auto *btnRow = new QHBoxLayout();
    auto *newBtn    = new QPushButton(tr("New…"), &dlg);
    auto *renameBtn = new QPushButton(tr("Rename…"), &dlg);
    auto *deleteBtn = new QPushButton(tr("Delete"), &dlg);
    auto *closeBtn  = new QPushButton(tr("Close"), &dlg);
    closeBtn->setProperty("variant", "primary");
    btnRow->addWidget(newBtn);
    btnRow->addWidget(renameBtn);
    btnRow->addWidget(deleteBtn);
    btnRow->addStretch();
    btnRow->addWidget(closeBtn);
    lay->addLayout(btnRow);

    // The tag list is refetched after every mutation, so the dialog always
    // shows server truth rather than a locally-patched guess.
    auto afterChange = [this, reload]() {
        refreshConversationTags();
        QTimer::singleShot(400, this, [reload]() { reload(); });
    };

    connect(newBtn, &QPushButton::clicked, &dlg, [this, afterChange, &dlg]() {
        bool okPressed = false;
        const QString name = QInputDialog::getText(&dlg, tr("New tag"),
            tr("Tag name:"), QLineEdit::Normal, QString(), &okPressed).trimmed();
        if (!okPressed || name.isEmpty())
            return;
        m_api->createConversationTag(name, [afterChange](bool ok, const QJsonObject &, int st) {
            if (!ok) { qWarning() << "tags: create failed" << st; return; }
            afterChange();
        });
    });

    connect(renameBtn, &QPushButton::clicked, &dlg, [this, list, afterChange, &dlg]() {
        auto *item = list->currentItem();
        if (!item || !(item->flags() & Qt::ItemIsEnabled))
            return;
        const QString id = item->data(Qt::UserRole).toString();
        if (id.isEmpty())
            return;
        bool okPressed = false;
        const QString name = QInputDialog::getText(&dlg, tr("Rename tag"),
            tr("Tag name:"), QLineEdit::Normal, item->text(), &okPressed).trimmed();
        if (!okPressed || name.isEmpty() || name == item->text())
            return;
        m_api->renameConversationTag(id, name, [afterChange](bool ok, const QJsonObject &, int st) {
            if (!ok) { qWarning() << "tags: rename failed" << st; return; }
            afterChange();
        });
    });

    connect(deleteBtn, &QPushButton::clicked, &dlg, [this, list, afterChange, &dlg]() {
        auto *item = list->currentItem();
        if (!item || !(item->flags() & Qt::ItemIsEnabled))
            return;
        const QString id = item->data(Qt::UserRole).toString();
        if (id.isEmpty())
            return;
        // Name the tag in the prompt — "Delete this tag?" is the kind of
        // question people answer yes to and then regret. The server cascades
        // the delete across every conversation it was on, so this is not
        // recoverable from the client.
        if (QMessageBox::question(&dlg, tr("Delete tag"),
                tr("Delete the tag “%1”?\n\nIt will be removed from every "
                   "conversation you put it on. This cannot be undone.")
                    .arg(item->text()),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes)
            return;
        m_api->deleteConversationTag(id, [this, id, afterChange](bool ok,
                                                                 const QJsonObject &, int st) {
            if (!ok) { qWarning() << "tags: delete failed" << st; return; }
            // If the deleted tag was the active filter, drop back to "all" —
            // otherwise the sidebar filters on an id the server no longer has.
            if (m_sidebar->tagFilter() == id)
                applyTagFilter(QString(), QString());
            afterChange();
        });
    });

    connect(closeBtn, &QPushButton::clicked, &dlg, &QDialog::accept);
    dlg.exec();
}

void MainWindow::populateTagAssignMenu(QMenu *parent, const QString &token)
{
    if (!m_auth || !m_auth->supportsConversationTags() || token.isEmpty())
        return;

    auto *tagMenu = parent->addMenu(tr("Tags"));
    const QStringList current = m_conversations->tagIdsForToken(token);

    bool anyCustom = false;
    for (const talq::ConversationTag &t : m_tags) {
        // Only CUSTOM tags are assignable. "Favourites" and "Other" are
        // computed by the client (favourite flag / has-no-tags), so offering
        // them here would be a checkbox that cannot be honoured.
        if (!t.isCustom())
            continue;
        anyCustom = true;
        const QString id = QString::fromStdString(t.id);
        QAction *a = tagMenu->addAction(QString::fromStdString(t.name));
        a->setCheckable(true);
        a->setChecked(current.contains(id));
        connect(a, &QAction::triggered, this, [this, token, id](bool checked) {
            // Read-modify-write: the endpoint REPLACES the whole set, so
            // sending just this id would strip every other tag. toggledTagSet
            // is the tested authority for that.
            std::vector<std::string> cur;
            for (const QString &s : m_conversations->tagIdsForToken(token))
                cur.push_back(s.toStdString());
            const std::vector<std::string> next =
                talq::toggledTagSet(cur, id.toStdString(), checked);
            QStringList out;
            for (const std::string &s : next)
                out << QString::fromStdString(s);
            m_api->assignConversationTags(token, out,
                [this](bool ok, const QJsonObject &, int status) {
                    if (!ok) {
                        qWarning() << "tags: assign failed (status" << status << ")";
                        return;
                    }
                    // The response carries the updated room, but a full
                    // refresh keeps one source of truth for the sidebar.
                    m_conversations->refresh();
                });
        });
    }

    if (!anyCustom) {
        QAction *none = tagMenu->addAction(tr("No tags yet"));
        none->setEnabled(false);
    }

    tagMenu->addSeparator();
    QAction *create = tagMenu->addAction(tr("New tag…"));
    connect(create, &QAction::triggered, this, [this, token]() {
        bool okPressed = false;
        const QString name = QInputDialog::getText(
            this, tr("New tag"), tr("Tag name:"), QLineEdit::Normal,
            QString(), &okPressed).trimmed();
        if (!okPressed || name.isEmpty())
            return;
        m_api->createConversationTag(name, [this, token](bool ok,
                                                          const QJsonObject &data,
                                                          int status) {
            if (!ok) {
                qWarning() << "tags: create failed (status" << status << ")";
                return;
            }
            // Assign the brand-new tag to the conversation the user opened the
            // menu on — creating a tag from a conversation's own menu and then
            // NOT applying it would be a surprising no-op.
            const QString newId = data.value(QStringLiteral("id")).toString();
            refreshConversationTags();
            if (newId.isEmpty() || token.isEmpty())
                return;
            QStringList out = m_conversations->tagIdsForToken(token);
            if (!out.contains(newId))
                out << newId;
            m_api->assignConversationTags(token, out,
                [this](bool assignOk, const QJsonObject &, int) {
                    if (assignOk)
                        m_conversations->refresh();
                });
        });
    });
}

// ═══════════════════════════════════════════════════════
// Sidebar folders (local; the data rules live in core/FolderLogic.h, the file in
// core/FolderStore.cpp, the painting in painter/SidebarPainter.cpp)
// ═══════════════════════════════════════════════════════

namespace {

// Asks for a folder name. std::nullopt = the user cancelled; a present but empty
// (or blank) string = they confirmed an empty box, which the store refuses with
// EmptyName and reportFolderResult() explains. The two must stay distinct: a
// cancel says nothing, an empty name gets a message.
//
// Deliberately NO setMaxLength(40): QLineEdit counts UTF-16 units, so it would
// cut an emoji pair in half and stop short of the limit for anything outside
// the BMP. talq::normaliseFolderName() truncates to 40 CODE POINTS, and the
// sidebar shows what was stored.
std::optional<QString> askFolderName(QWidget *parent, const QString &title,
                                     const QString &label, const QString &initial)
{
    bool accepted = false;
    const QString text = QInputDialog::getText(parent, title, label, QLineEdit::Normal,
                                               initial, &accepted);
    if (!accepted)
        return std::nullopt;
    return text;
}

// A folder name as menu text. In a QAction '&' marks a mnemonic, so "R&D" would
// read "RD" with the D underlined; the doubled form shows the ampersand.
QString folderMenuText(const QString &name)
{
    QString t = name;
    t.replace(QLatin1Char('&'), QLatin1String("&&"));
    return t;
}

} // namespace

void MainWindow::attachFolders()
{
    if (!m_folders || !m_auth)
        return;
    // Computed ONCE per login and kept. The canonical Nextcloud user id, not the
    // login name (LDAP / e-mail logins differ). An empty server URL or user id
    // gives an empty key, and then folders stay off rather than guess an account.
    const QString key = talq::accountScopeKey(m_auth->serverUrl(), m_auth->userId());
    if (key.isEmpty()) {
        qWarning() << "folders: no account identity yet, folders stay off";
        detachFolders();
        return;
    }
    // Settings sync needs nothing from the folder store, so it attaches here, before the folder
    // file is opened (and even when that fails). Its own guard makes a repeat a no-op.
    attachSettingsSync(key);
    // The chats' own sounds (#187): same key, same rule; its own guard makes a repeat a no-op too.
    if (m_notifications)
        m_notifications->attachChatSounds(key);
    if (m_folders->isAttached() && m_folderScopeKey == key)
        return;   // already this account's
    // A new account (or the first): the notices and the switch's memory start
    // clean, so nothing of another account's episode, spacing or refusal leaks in.
    // A new attach is also the only thing that clears a stop for a quit. After a
    // real quit no attach comes, so in practice it stays set until the process ends.
    m_folderSyncStopped = false;
    resetFolderNotices();
    onFolderSyncSwitchEvent(talq::FolderSyncSwitchEvent::Attached);   // writes nothing (D17, D28)
    m_folderScopeKey = key;
    m_foldersLoadFailed = false;
    // Folder sync's switch is READ here, because the Settings dialog is built
    // lazily; this path never writes it (the key is shared by every install of TalQ
    // on one PC). Read BEFORE the store attaches, so nothing sits
    // between the store's attach and the controller's.
    const QString syncKey = talq::folderSyncEnabledKey(key);
    const bool syncOn = !syncKey.isEmpty() && m_settings.value(syncKey, false).toBool();
    if (!m_folders->attach(key)) {
        // Logged here, once per login: attach() only runs again after the next
        // login flip, and there is deliberately no retry timer. The funnel's
        // "Group by" submenu says so, so folders are not simply "gone".
        qWarning() << "folders: the folder file for this account could not be opened; "
                      "folders stay off for this session";
        m_folderScopeKey.clear();
        m_foldersLoadFailed = true;
        if (m_folderSync)
            m_folderSync->detach();   // nothing to sync; no network call
    } else if (m_folderSync) {
        // Right after the store's attach: the controller reads the store's
        // generation and load facts now. With the switch on it arms its own
        // login pull and poll; it sends nothing from here.
        m_folderSync->attach(syncOn);
    }
    // attach() emits changed() when it attached (or dropped a previous account),
    // which already pushed. This covers the refusal that attached nothing.
    pushFoldersToSidebar();
    syncGroupByMenu();   // the passive notice follows the store's new state
    pushFolderSyncUi();  // ... and so does the Settings row
}

void MainWindow::detachFolders()
{
    // Sync goes first, the store second (spec "Logout"): the controller drops its
    // reply and timers while the store is still this account's, and sends nothing
    // (logout() has already cleared the credentials). No final upload: a pending
    // change is a base diff and goes out at the next login.
    if (m_folderSync)
        m_folderSync->detach();
    // Settings sync, as a sign-out: nothing is sent (logout() has cleared the credentials) and the
    // sidecar is forgotten, so the next sign-in is a first contact where the file wins (S12).
    if (m_settingsSync)
        m_settingsSync->detach(/*forgetSidecar*/ !m_auth->keepsSession());
    m_settingsSyncScope.clear();
    // The chats' own sounds: forgotten in memory only, the stored value comes back at the next sign-in.
    if (m_notifications)
        m_notifications->detachChatSounds();
    m_settingsSyncRefusal.clear();
    resetFolderNotices();
    onFolderSyncSwitchEvent(talq::FolderSyncSwitchEvent::Detached);   // writes nothing
    // The store detaches by the scope it captured at attach(): AuthManager::logout()
    // clears its serverUrl BEFORE it emits loggedInChanged() (no argument: the slot
    // reads isLoggedIn()), so the key cannot be rebuilt now. The file stays on disk
    // and the layout returns at the next login.
    if (m_folders)
        m_folders->detach();   // flushes first
    m_folderScopeKey.clear();
    m_foldersLoadFailed = false;   // the next login starts clean
    // Explicit, not left to changed(): a store that never attached emits nothing,
    // and the previous account's folders must not stay on screen.
    if (m_sidebar)
        m_sidebar->setFolders({}, false, {});
    syncGroupByMenu();   // the passive notice belongs to the account that just left
    pushFolderSyncUi();
    pushSettingsSyncUi();
}

// ── Folder sync: the Qt plumbing around core/FolderSyncUiLogic.h ──

void MainWindow::pushFolderSyncUi()
{
    if (!m_settingsDialog || !m_folderSync)
        return;   // the dialog is built lazily; every open pushes (openSettings)
    if (m_folderSyncStopped)
        return;   // stopped for a quit: the row keeps what it last showed
                  // (the detached controller would read as "switched off")
    talq::FolderSyncRowInputs in;
    in.signedIn = m_auth && m_auth->isLoggedIn();
    in.storeAttached = m_folders && m_folders->isAttached();
    in.storeLoadFailed = m_foldersLoadFailed;
    in.storeReadOnly = m_folders && m_folders->isReadOnly();
    in.storeNewerFormat = m_folders && m_folders->readOnlyReason() == FolderStore::NewerFormat;
    in.loadOutcome = m_folders ? m_folders->loadOutcome() : talq::FolderLoadOutcome::Detached;
    in.switchOn = m_folderSync->isEnabled();
    in.state = m_folderSync->state();
    in.pause = m_folderSync->pause();
    in.accountNotReady = m_folderSync->accountNotReady();
    in.lastSyncedMs = m_folderSync->lastSyncedMs();
    in.nowMs = QDateTime::currentMSecsSinceEpoch();   // WALL clock, display only (D34), read per push
    const QPair<int, int> shrink = m_folderSync->shrinkInfo();
    in.shrinkDropped = shrink.first;
    in.shrinkOf = shrink.second;
    in.refusalText = m_folderSyncRefusal;
    const talq::FolderSyncRow row = talq::folderSyncRow(in);

    // The texts are English SOURCE strings (FolderSyncNotices.h, FolderSyncUiLogic.h
    // and the controller's refusal): tr() looks each up whole. A composed line
    // ("Last synced: today 14:32", "2 of your 5 folders") matches no catalogue entry
    // and stays English until the app's own i18n work.
    const auto trText = [](const QString &source) {
        return source.isEmpty() ? QString() : MainWindow::tr(qUtf8Printable(source));
    };
    SettingsDialog::FolderSyncUi ui;
    ui.enabled = row.enabled;
    ui.available = row.available;
    ui.canSyncNow = row.canSyncNow;
    ui.whyNot = trText(row.whyNot);
    ui.statusText = trText(row.statusText);
    m_settingsDialog->setFolderSyncUi(ui);   // never emits (QSignalBlocker inside, D35)
}

void MainWindow::raiseFolderNotice(talq::NoticeId id)
{
    m_notices.offer(id, m_noticeClock.elapsed());
}

// The scheduler's loop (FolderSyncNotices.h): Show -> notifySilently, then report
// whether it went out (spent ONLY when it did: false is notifications off or Do
// Not Disturb, and the notice is held until the next kick()); Wait -> ask again
// when the spacing is over. The shape of the update-ready notice above.
void MainWindow::pumpNotices()
{
    if (!m_noticeTimer)
        return;
    const qint64 now = m_noticeClock.elapsed();
    talq::NoticeScheduler::Action a = m_notices.next(now);
    if (a.kind == talq::NoticeScheduler::Action::Show) {
        if (!m_notifications)
            return;   // nothing can be shown, and nothing is spent
        const talq::NoticeText text = talq::noticeText(a.id);
        // notifySilently ONLY: never a sound, shown focused or not. notify() would
        // chime for an unfocused window and drop the popup for a focused one.
        const bool shown = m_notifications->notifySilently(tr(text.title), tr(text.body));
        m_notices.delivered(a.id, now, shown);
        a = m_notices.next(now);   // a newer notice still in the slot waits out the spacing
    }
    if (a.kind == talq::NoticeScheduler::Action::Wait)
        m_noticeTimer->start(int(qBound<qint64>(1, a.waitMs, talq::kNoticeSpacingMs)));
    else
        m_noticeTimer->stop();
}

void MainWindow::resetFolderNotices()
{
    m_notices = talq::NoticeScheduler();
    if (m_noticeTimer)
        m_noticeTimer->stop();
}

void MainWindow::onFolderSyncSwitchEvent(talq::FolderSyncSwitchEvent event, const QString &reasonText)
{
    const talq::EnabledKeyWrite write = talq::enabledKeyWriteFor(event);
    // Never after a stop for a quit: the user's choice is not the dying session's.
    if (write != talq::EnabledKeyWrite::Nothing && !m_folderSyncStopped) {
        // The store's scope, as captured at login (empty once logged out: then
        // nothing is written under any name).
        const QString key = talq::folderSyncEnabledKey(m_folderScopeKey);
        if (!key.isEmpty())
            m_settings.setValue(key, write == talq::EnabledKeyWrite::WriteTrue);
    }
    m_folderSyncRefusal = talq::refusalTextAfter(event, m_folderSyncRefusal, reasonText);
}

// D18: no network call at quit. Every quit the app REQUESTS arms the shutdown
// watchdog at its trigger (tray Quit, the installer launch, the test hook, and
// aboutToQuit's backstop: ShutdownWatchdog.h), so that flag is the earliest "a
// quit was asked for" this window can see on the paths it does not run itself
// (Qt may then close the windows, and with close-to-tray that close minimises:
// a deactivation and a hide). m_folderSyncQuitting covers the rest: a close with
// close-to-tray off, Windows session end, the installer path itself.
bool MainWindow::folderSyncQuitting() const
{
    return m_folderSyncQuitting || talq::g_shutdownWatchdogArmed.load(std::memory_order_relaxed);
}

// Called only where the process is certain to end (aboutToQuit; the installer
// launched; a close while the shutdown watchdog is armed). The flag alone gates
// MainWindow's hooks; the controller's OWN timers (the edit debounce, the poll)
// would still fire while the process winds down, so it is detached as well. The
// store is flushed FIRST: a write that failed earlier reaches disk, and its saved()
// still reaches the controller, which updates the sidecar. A change not yet sent
// goes out at the next start (it is a base diff). Not called for a close with
// close-to-tray off or for Windows session end: either can turn out not to quit (a
// call window keeps the app alive, a shutdown is cancelled), and if they do quit,
// aboutToQuit follows.
void MainWindow::stopFolderSyncForQuit()
{
    m_folderSyncQuitting = true;
    // FIRST: from here the Settings row is frozen and the switch and Sync now do
    // nothing. Otherwise the detach below would push an available row with the
    // switch unchecked (the controller is no longer enabled) into a dialog that is
    // still open, and a click on it in the seconds before the exit would reach
    // enable()'s refusal and write enabled=false over the user's stored true.
    m_folderSyncStopped = true;
    if (m_folders)
        m_folders->flush();   // a no-op when the store is clean
    if (m_folderSync)
        m_folderSync->detach();   // no network call, no sidecar write
    if (m_settingsSync)
        m_settingsSync->detach(/*forgetSidecar*/ false);   // no network call; the sidecar stays
    // A fresh, empty scheduler and a stopped timer: no held or pending notice is
    // shown while the process winds down (a status change would otherwise ask again).
    resetFolderNotices();
}

// ── Settings sync (#67): the Qt plumbing around core/SettingsSyncController.h ──

void MainWindow::attachSettingsSync(const QString &scopeKey)
{
    if (!m_settingsSync)
        return;
    if (!m_auth->slot().isEmpty())
        return;   // the look of the app follows the first account only
    if (m_settingsSync->isAttached() && m_settingsSyncScope == scopeKey)
        return;   // already this account's
    m_settingsSyncScope = scopeKey;
    m_settingsSyncRefusal.clear();
    // The switch is READ here and never written at attach: the key is shared by every install of
    // TalQ on this PC. With it on, the controller arms its own sign-in pull; nothing is sent from here.
    const QString key = talq::settingssync::enabledKey(scopeKey);
    const bool on = !key.isEmpty() && m_settings.value(key, false).toBool();
    m_settingsSync->attach(scopeKey, on, QApplication::activeWindow() != nullptr);
    pushSettingsSyncUi();
}

// "In front" for settings sync (S15): some TalQ window is active. Every change of the focused window
// and every hide of this one lands here. The answer is read one event-loop turn later (whether
// QApplication::activeWindow() already names the new window inside the event is not verified, D36),
// and only an EDGE reaches the controller: moving between TalQ's own windows (this one, Settings, the
// call window, a prompt) is none. So leaving TalQ from any of them stops the poll, and hiding this
// window while the call window is active does not.
// Quitting (D18, no network call at quit). A quit that is certain (the shutdown watchdog's flag, or
// the controller detached by stopFolderSyncForQuit) takes no edge at all. A real close of this window
// only MAY quit: the call window keeps the app running, and m_folderSyncQuitting then stays set until
// this window is shown or active again. So the edges still count while it is set, or leaving TalQ from
// the call window would never stop the poll, but leaving sends nothing: the check the close's own
// hide queues is posted ahead of the quit Qt posts for the last window (quitAutomatically), so it runs
// first, and must not start a push.
void MainWindow::checkSettingsSyncFront()
{
    if (!m_settingsSync)
        return;
    QTimer::singleShot(0, this, [this]() {
        if (!m_settingsSync || m_folderSyncStopped
            || talq::g_shutdownWatchdogArmed.load(std::memory_order_relaxed))
            return;
        const bool active = QApplication::activeWindow() != nullptr;
        if (active == m_settingsSync->windowActive())
            return;
        if (active)
            m_settingsSync->onWindowActivated();   // a pull, at most every 2 minutes; the poll starts
        else
            m_settingsSync->onWindowDeactivated(/*mayPush*/ !m_folderSyncQuitting);   // the poll stops
    });
}

void MainWindow::pushSettingsSyncUi()
{
    if (!m_settingsDialog || !m_settingsSync)
        return;   // the dialog is built lazily; every open pushes (openSettings)
    if (m_folderSyncStopped)
        return;   // stopped for a quit: the row keeps what it last showed
    SettingsDialog::SettingsSyncUi ui;
    ui.enabled = m_settingsSync->isEnabled();
    ui.available = m_auth && m_auth->isLoggedIn() && m_settingsSync->isAttached();
    QString source;
    if (ui.enabled) {
        source = talq::settingssync::statusLine(m_settingsSync->state(), m_settingsSync->pause(),
                                               m_settingsSync->lastSyncedMs(),
                                               QDateTime::currentMSecsSinceEpoch(),   // WALL clock, display only
                                               m_settingsSync->accountNotReady());
        ui.canSyncNow = talq::syncNowOffered(m_settingsSync->state(), m_settingsSync->pause());
    } else {
        source = m_settingsSyncRefusal;
    }
    // English source strings looked up whole, as the folder row's are ("Last synced: ..." stays
    // English until the app's own i18n work).
    ui.statusText = source.isEmpty() ? QString() : tr(qUtf8Printable(source));
    m_settingsDialog->setSettingsSyncUi(ui);   // never emits (QSignalBlocker inside)
}

void MainWindow::pushDebugLogUi()
{
    if (!m_settingsDialog || !m_debugLog)
        return;   // the dialog is built lazily; ensureSettingsDialog and every open push
    SettingsDialog::DebugLogUi ui;
    ui.visible = m_debugLog->available();
    ui.busy = m_debugLog->isSending();
    ui.status = m_debugLog->statusText();
    ui.sent = !ui.busy && m_debugLog->lastSent();
    m_settingsDialog->setDebugLogUi(ui);
}

void MainWindow::noteSettingsChange(const char *key)
{
    if (m_settingsSync && !m_folderSyncStopped)
        m_settingsSync->noteLocalChange(QString::fromLatin1(key));
}

void MainWindow::applySyncedSettings(const talq::settingssync::LocalMap &values)
{
    namespace ss = talq::settingssync;
    for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
        const QString &key = it.key();
        const ss::SettingValue &v = it.value();
        // Defence in depth (M6): a value desktop cannot show (a phone's "Follow phone", a sound
        // picked from a phone's list) must never reach native storage. NotificationManager rewrites
        // an unknown sound id to chime and CallManager synthesises a ring for an unknown ringtone,
        // so storing one would corrupt the setting.
        if (!ss::desktopCanShow(key, v))
            continue;
        if (key == QLatin1String("theme")) {
            applyThemeId(PainterTheme::themeFromId(v.token, m_themeId), /*fromSync*/ true);
        } else if (key == QLatin1String("chat_background")) {
            applyChatPattern(v.token, /*fromSync*/ true);
        } else if (key == QLatin1String("list_sort")) {
            const int mode = ss::sortModeFromWire(v.token);
            if (mode >= 0)
                applySortMode(mode);
        } else if (key == QLatin1String("list_filter")) {
            const int mode = ss::filterModeFromWire(v.token);
            if (mode >= 0)
                applyFilterMode(mode);
        } else if (key == QLatin1String("message_sound")) {
            // Stored first (M5b): setSoundId returns early on the value already in effect. Its
            // "picked" marker (written even then) makes a synced chime read back as set, not as the
            // first start's default. No audition: that is feedback for a person's own pick.
            m_settings.setValue(QStringLiteral("Notifications/soundId"), v.token);
            if (m_notifications)
                m_notifications->setSoundId(v.token);
        } else if (key == QLatin1String("ringtone")) {
            // CallManager reads it at the next ring; a ring in progress is not changed.
            m_settings.setValue(QStringLiteral("Calls/incomingRingtone"), v.token);
        } else if (key == QLatin1String("call_background")) {
            // The ONE writer of a synced call background (it always stores, M5b, and refuses
            // "custom"), on its own QSettings with no group open, then the live apply: CallManager
            // re-reads Talk/Backgrounds/* and changes a call in progress at once, so no hold is
            // needed. No nudge: settings sync's own apply is not a local change.
            QSettings bg(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
            if (ss::storeCallBackground(bg, v.token) && m_callManager)
                m_callManager->applyBackgroundSettings();
        } else if (key == QLatin1String("chat_list")) {
            m_settings.setValue(talq::topicview::listModeKey(), v.token);
            m_settings.remove(QStringLiteral("Sidebar/pinnedFromTopics"));
            m_listByHand.reset();
            applyTopicView();
        } else if (key == QLatin1String("account_view")) {
            m_settings.setValue(talq::accounts::viewKey(), v.token);
            placeAccounts();
        } else if (key == QLatin1String("topic_view")) {
            m_settings.setValue(talq::topicview::defaultKey(), v.token);
            applyTopicView();
        } else if (key == QLatin1String("count_muted")) {
            // Stored first (M5b): the setter returns early on the value already in effect.
            m_settings.setValue(QStringLiteral("Notifications/countMuted"), v.flag);
            if (m_notifications)
                m_notifications->setCountMutedChats(v.flag);
        } else if (ss::isStickerKey(key)) {
            auto &store = talq::stickers::Store::instance();
            if (v.flag) store.addSet(ss::stickerSetOf(key));
            else store.removeSet(ss::stickerSetOf(key));
        }
    }
    // An open Settings dialog shows the new values (its controls are re-read with signals blocked).
    if (m_settingsDialog)
        m_settingsDialog->reloadSyncedSettings();
}

void MainWindow::applyChatPattern(const QString &id, bool fromSync)
{
    m_settings.setValue(ChatPattern::settingsKey(), id);   // the same store SettingsDialog writes it to
    if (m_chatPainter)
        m_chatPainter->setChatPattern(ChatPattern::fromId(id));
    if (!fromSync)
        noteSettingsChange("chat_background");
}

void MainWindow::applySortMode(int mode)
{
    if (!m_sidebar)
        return;
    m_sidebar->setSortMode(mode);
    if (m_sortGroup) {
        for (QAction *a : m_sortGroup->actions()) {
            if (a->data().toInt() == mode)
                a->setChecked(true);
        }
    }
    m_settings.beginGroup("Sidebar");
    m_settings.setValue("sortMode", mode);
    m_settings.endGroup();
    restyleChrome();
}

void MainWindow::applyFilterMode(int mode)
{
    if (!m_sidebar)
        return;
    // Every change of the view forgets the Unread button's "back" (core/UnreadToggleLogic.h);
    // toggleUnreadView() records it again after this call when the change was its own tap. Not
    // on a re-apply of the view already on (a synced value can be the current one).
    if (m_sidebar->filterMode() != mode)
        m_viewBeforeUnread = SidebarPainter::FilterAll;
    m_sidebar->setFilterMode(mode);
    if (m_filterGroup) {
        for (QAction *a : m_filterGroup->actions()) {
            if (a->data().toInt() == mode)
                a->setChecked(true);
        }
    }
    m_settings.beginGroup("Sidebar");
    m_settings.setValue("filterMode", mode);
    m_settings.endGroup();
    restyleChrome();
}

void MainWindow::toggleUnreadView()
{
    if (!m_sidebar)
        return;
    const talq::unreadtoggle::Tap step = talq::unreadtoggle::tap(
        m_sidebar->filterMode(), m_viewBeforeUnread,
        SidebarPainter::FilterUnread, SidebarPainter::FilterAll);
    applyFilterMode(step.mode);
    m_viewBeforeUnread = step.remembered;   // after the call: applyFilterMode forgets on a change
    // A local pick, exactly as the menu's: settings sync must see it (list_filter).
    noteSettingsChange("list_filter");
}

void MainWindow::pushFoldersToSidebar()
{
    if (!m_sidebar || !m_folders)
        return;
    const talq::FolderState &s = m_folders->state();
    m_sidebar->setFolders(s.folders, s.otherCollapsed, s.assign);
    refreshFolderStrip();
}

bool MainWindow::tagGroupingAvailable() const
{
    // The same condition under which the old "Group by tag" item existed: it was
    // added by rebuildTagFilterMenu() only for a server with tags and a tag list.
    return m_auth && m_auth->supportsConversationTags() && !m_tags.isEmpty();
}

void MainWindow::syncGroupByMenu()
{
    if (!m_groupModeGroup || !m_sidebar)
        return;
    const int mode = static_cast<int>(m_sidebar->groupMode());
    const bool tagsOk = tagGroupingAvailable();
    for (QAction *a : m_groupModeGroup->actions()) {
        const int m = a->data().toInt();
        // Tags is offered only where it can work, and has no click path otherwise.
        // The CHOSEN mode is never overridden: a saved Tags stays Tags while the
        // tag list is still loading or the server is older (the sidebar then shows
        // a flat list, as it always did), and shows as checked-but-disabled.
        if (m == talq::kSidebarGroupTags)
            a->setEnabled(tagsOk);
        if (m == mode)
            a->setChecked(true);   // exclusive group: unchecks the others
    }
    if (m_groupNewFolderAct)
        m_groupNewFolderAct->setEnabled(m_folders && m_folders->isAttached());

    // The passive notice. A read-only store shows NO folders (it refuses every
    // change and nothing is written back), and a store that failed to load shows
    // none either; without a line here the user would only find out by trying an
    // action, and could reasonably think their folders were gone. The wording
    // differs because the cause, and so the remedy, does.
    if (m_groupNoticeAct) {
        QString notice;
        if (m_folders && m_folders->isAttached()) {
            switch (m_folders->readOnlyReason()) {
            case FolderStore::None:
                break;
            case FolderStore::NewerFormat:
                notice = tr("Folders are hidden: saved by a newer version of TalQ.");
                break;
            case FolderStore::CouldNotSetAside:
                notice = tr("Folders are read-only: the folders file could not be updated.");
                break;
            }
        } else if (m_foldersLoadFailed) {
            notice = tr("Folders could not be loaded. Restart TalQ to try again.");
        }
        m_groupNoticeAct->setText(notice);
        m_groupNoticeAct->setVisible(!notice.isEmpty());
        if (m_groupNoticeSep)
            m_groupNoticeSep->setVisible(!notice.isEmpty());
    }
}

void MainWindow::applyGroupMode(int mode, bool persist)
{
    if (mode < talq::kSidebarGroupNone || mode > talq::kSidebarGroupFolders)
        mode = talq::kSidebarGroupNone;
    if (m_sidebar)
        m_sidebar->setGroupMode(static_cast<SidebarPainter::GroupMode>(mode));
    refreshFolderStrip();
    if (persist) {
        m_settings.beginGroup("Sidebar");
        m_settings.setValue("groupMode", mode);
        // Builds before folders read only this key. Keep it true exactly when the
        // mode is Tags, so a downgrade still behaves.
        m_settings.setValue("groupByTag", mode == talq::kSidebarGroupTags);
        m_settings.endGroup();
    }
    syncGroupByMenu();
}

bool MainWindow::folderScopeIs(const QString &scope) const
{
    return m_folders && m_folders->isAttached() && m_folders->scopeKey() == scope;
}

void MainWindow::reportFolderResult(talq::FolderResult result, const QString &typedName,
                                    bool filing)
{
    using talq::FolderResult;
    // Every folder message is PLAIN text. QMessageBox's default is AutoText, which
    // renders anything that looks like markup, and a folder name is whatever the
    // user typed: "<i>a</i>" would lose its tags and "x &lt; y" would come back as
    // "x < y". Escaping the name instead would not do (under AutoText "R&D" would
    // then show a literal "R&amp;D"), so the format is pinned and the name is left
    // exactly as typed. An instance, because the static helpers cannot set it.
    auto say = [this](QMessageBox::Icon icon, const QString &text) {
        // The box is application-modal and runs its own event loop. Held for the
        // whole of it, so a remote folder change waits until it is dismissed.
        FolderDialogDepth guard(m_folderDialogDepth);
        QMessageBox box(icon, tr("Folders"), text, QMessageBox::Ok, this);
        box.setTextFormat(Qt::PlainText);
        box.exec();
    };
    switch (result) {
    case FolderResult::Ok:
    case FolderResult::Unchanged:
        return;   // nothing to say: it worked, or there was nothing to do
    case FolderResult::EmptyName:
        say(QMessageBox::Information, tr("Please type a name for the folder."));
        return;
    case FolderResult::DuplicateName:
        // The name as it was STORED-style (trimmed, spaces simplified), which is
        // what the existing folder is compared against.
        say(QMessageBox::Information,
            tr("You already have a folder called “%1”.")
                .arg(talq::normaliseFolderName(typedName)));
        return;
    case FolderResult::TooMany:
        say(QMessageBox::Information,
            filing ? tr("You can file up to %1 chats in folders.").arg(talq::kMaxAssignments)
                   : tr("You can have up to %1 folders.").arg(talq::kMaxFolders));
        return;
    case FolderResult::ReadOnly:
        // Two causes, two remedies: the reason is the store's, not a guess.
        if (m_folders && m_folders->readOnlyReason() == FolderStore::CouldNotSetAside)
            say(QMessageBox::Warning,
                tr("Your folders file could not be opened for changes. Close any program "
                   "that is using it and restart TalQ."));
        else
            say(QMessageBox::Warning,
                tr("Your folders were saved by a newer version of TalQ, so this version "
                   "can't change them."));
        return;
    case FolderResult::NotAttached:
        // No account is attached (not logged in, or the file could not be opened).
        // Nothing the user can act on; attachFolders() already logged why.
        qInfo() << "folders: an action was ignored because no account is attached";
        return;
    case FolderResult::BadToken:
    case FolderResult::NotFound:
        // Should not happen: the menus only offer valid tokens and existing folders,
        // and each action re-checks. Worth a line if it ever does.
        qWarning() << "folders: an action was refused (result" << int(result) << ")";
        return;
    }
}

bool MainWindow::folderApplyAllowed() const
{
    return m_sidebar && !m_sidebar->isDragInProgress() && m_folderDialogDepth == 0;
}

bool MainWindow::createFolderInteractive(const QString &scope, QString *outId)
{
    if (outId)
        outId->clear();
    if (!folderScopeIs(scope))
        return false;
    // Refuse BEFORE asking for a name when no name could work.
    if (m_folders->isReadOnly()) {
        reportFolderResult(talq::FolderResult::ReadOnly);
        return false;
    }
    if (m_folders->state().folders.size() >= talq::kMaxFolders) {
        reportFolderResult(talq::FolderResult::TooMany);
        return false;
    }
    // Held while the name box is open, so a remote change cannot land under it
    // (newFolderForChat's dialog is this one). reportFolderResult() holds the
    // gate for its own message boxes.
    FolderDialogDepth guard(m_folderDialogDepth);
    const std::optional<QString> typed =
        askFolderName(this, tr("New folder"), tr("Folder name:"), QString());
    if (!typed)
        return false;   // cancelled: say nothing
    // The dialog ran its own event loop. If the account changed under it (a
    // logout), the folder must not be created in the next account's store.
    if (!folderScopeIs(scope))
        return false;
    const talq::FolderResult r = m_folders->createFolder(*typed, outId);
    if (r != talq::FolderResult::Ok) {
        reportFolderResult(r, *typed);
        return false;
    }
    // The store keeps kMaxFolderNameChars code points; a cut name would otherwise
    // just appear shorter in the sidebar with no word why. About 4 s, as below.
    bool shortened = false;
    talq::normaliseFolderName(*typed, &shortened);
    if (shortened)
        showToastFor(tr("The folder name was shortened to %1 characters.")
                         .arg(talq::kMaxFolderNameChars), 4000);
    return true;
}

void MainWindow::newFolderFromFunnel()
{
    if (!m_folders || !m_folders->isAttached())
        return;
    QString id;
    if (!createFolderInteractive(m_folders->scopeKey(), &id))
        return;
    // Asking for a folder and not seeing it would be odd: show them.
    applyGroupMode(talq::kSidebarGroupFolders, /*persist*/ true);
}

void MainWindow::newFolderForChat(const QString &scope, const QString &token)
{
    if (!folderScopeIs(scope))
        return;
    // Spec D2: the FIRST folder switches the grouping to Folders; later ones leave
    // the mode alone (a user who chose Tags or None with folders already there
    // meant it).
    const bool firstFolder = m_folders->state().folders.isEmpty();
    QString id;
    if (!createFolderInteractive(scope, &id))
        return;
    if (firstFolder)
        applyGroupMode(talq::kSidebarGroupFolders, /*persist*/ true);
    // File THIS chat, by the token captured when the menu opened. No event loop
    // has run since createFolderInteractive() checked the account.
    reportFolderResult(m_folders->assign(token, id), QString(), /*filing*/ true);
}

void MainWindow::renameFolderInteractive(const QString &scope, const QString &folderId)
{
    if (!folderScopeIs(scope))
        return;
    const int idx = talq::folderIndexOf(m_folders->state(), folderId);
    if (idx < 0)
        return;   // deleted since the menu opened
    // A copy: the dialog's event loop can change the store under a reference.
    const QString current = m_folders->state().folders.at(idx).name;
    // Held while the name box is open: a remote change must not land under it.
    FolderDialogDepth guard(m_folderDialogDepth);
    const std::optional<QString> typed =
        askFolderName(this, tr("Rename folder"), tr("Folder name:"), current);
    if (!typed)
        return;
    if (!folderScopeIs(scope))
        return;
    const talq::FolderResult r = m_folders->renameFolder(folderId, *typed);
    if (r == talq::FolderResult::NotFound) {
        // The folder went away (another computer deleted it) between the click
        // and the OK. reportFolderResult() would only log it, and the name the
        // user just typed would vanish with no word: say so. A user-action path,
        // not a network callback, so a toast is safe here.
        // About 4 s: a sentence this long needs 2.5 to 3 s to read.
        showToastFor(tr("That folder was removed on another computer."), 4000);
        return;
    }
    reportFolderResult(r, *typed);
    // Also on Unchanged: a long name whose first 40 characters are the current
    // name changes nothing, and the toast says why.
    bool shortened = false;
    talq::normaliseFolderName(*typed, &shortened);
    if (shortened && !talq::isRefusal(r))
        showToastFor(tr("The folder name was shortened to %1 characters.")
                         .arg(talq::kMaxFolderNameChars), 4000);
}

void MainWindow::fileChatInFolder(const QString &scope, const QString &token,
                                  const QString &folderId)
{
    if (!folderScopeIs(scope))
        return;
    // assign() re-checks that the folder still exists (NotFound if it was
    // deleted since the menu opened) and that the token is valid.
    reportFolderResult(m_folders->assign(token, folderId), QString(), /*filing*/ true);
}

void MainWindow::populateFolderAssignMenu(QMenu *parent, const QString &token)
{
    // Not gated on any server capability: folders are local. Only on there being
    // an account to keep them for, and a token that can name a chat.
    if (!m_folders || !m_folders->isAttached() || !talq::isTalkToken(token))
        return;

    const talq::FolderState &st = m_folders->state();
    const QString scope = m_folders->scopeKey();
    const QString current = talq::folderOf(st, token);   // empty = unfiled (Other)

    QMenu *sub = parent->addMenu(tr("Move to folder"));
    // Every action below captures the TOKEN and folder id as they were when this
    // menu opened, never a model row: the room list refreshes every 30 s and can
    // reorder while a menu is open. They also capture the account scope, so an
    // action from a menu opened for one account cannot touch the next one's.
    if (!st.folders.isEmpty()) {
        // Exclusive: clicking the folder a chat is already in keeps it checked
        // (and files it where it is, a no-op) instead of unchecking it.
        auto *group = new QActionGroup(sub);
        group->setExclusive(true);
        for (const talq::Folder &f : st.folders) {
            QAction *a = sub->addAction(folderMenuText(f.name));
            a->setCheckable(true);
            a->setChecked(f.id == current);
            group->addAction(a);
            connect(a, &QAction::triggered, this, [this, scope, token, id = f.id]() {
                fileChatInFolder(scope, token, id);
            });
        }
        sub->addSeparator();
    }

    QAction *create = sub->addAction(tr("New folder…"));
    connect(create, &QAction::triggered, this, [this, scope, token]() {
        newFolderForChat(scope, token);
    });

    if (!st.folders.isEmpty()) {
        QAction *remove = sub->addAction(tr("Remove from folder"));
        remove->setEnabled(!current.isEmpty());
        connect(remove, &QAction::triggered, this, [this, scope, token]() {
            fileChatInFolder(scope, token, QString());
        });
    }
}

// A glyph of the Windows icon font as a menu's icon.
static QIcon glyphIcon(const QString &glyph, const QColor &ink)
{
    QPixmap px(40, 40);
    px.setDevicePixelRatio(2);
    px.fill(Qt::transparent);
    QPainter p(&px);
    QFont f;
    f.setFamilies({ QStringLiteral("Segoe Fluent Icons"), QStringLiteral("Segoe MDL2 Assets") });
    f.setPixelSize(16);
    p.setFont(f);
    p.setPen(ink);
    p.drawText(QRect(0, 0, 20, 20), Qt::AlignCenter, glyph);
    return QIcon(px);
}

void MainWindow::showFolderHeaderMenu(const QString &folderId, qreal globalX, qreal globalY)
{
    if (!m_folders || !m_folders->isAttached())
        return;
    const talq::FolderState &st = m_folders->state();
    const int idx = talq::folderIndexOf(st, folderId);
    if (idx < 0)
        return;   // gone since the click
    const QString scope = m_folders->scopeKey();
    const int last = int(st.folders.size()) - 1;

    // popup(), not exec(): this runs from the painter's mouseReleaseEvent, and the
    // menu deletes itself when it closes.
    auto *menu = new QMenu(this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    QAction *rename = menu->addAction(tr("Rename…"));
    QMenu *icons = menu->addMenu(tr("Icon"));
    const QString icon = talq::foldericons::iconOf(m_settings, folderId, st.folders[idx].name);
    for (const talq::foldericons::Icon &i : talq::foldericons::all()) {
        const QString id = QString::fromLatin1(i.id);
        QAction *a = icons->addAction(glyphIcon(talq::foldericons::glyph(id), PainterTheme(m_themeId).textPrimary), tr(i.name));
        QFont f = a->font();
        f.setBold(id == icon);
        a->setFont(f);
        connect(a, &QAction::triggered, this, [this, folderId, id]() {
            m_settings.setValue(talq::foldericons::key(folderId), id);
            refreshFolderStrip();
        });
    }
    QAction *up     = menu->addAction(tr("Move up"));
    QAction *down   = menu->addAction(tr("Move down"));
    up->setEnabled(idx > 0);        // the one that cannot move is greyed out
    down->setEnabled(idx < last);
    // The whole list into name order; greyed out when it already is (FolderLogic.h, "Folder order").
    QAction *sortAz = menu->addAction(tr("Sort folders A to Z"));
    sortAz->setEnabled(!talq::foldersInNameOrder(st));
    menu->addSeparator();
    // No confirmation (spec D15): deleting a folder loses nothing, its chats go back to Other.
    QAction *del = menu->addAction(tr("Delete folder"));

    // The id is captured by value and the store re-checks it when the action
    // fires: the folder may be gone by then.
    connect(rename, &QAction::triggered, this, [this, scope, folderId]() {
        renameFolderInteractive(scope, folderId);
    });
    connect(up, &QAction::triggered, this, [this, scope, folderId]() {
        if (folderScopeIs(scope))
            reportFolderResult(m_folders->moveFolder(folderId, -1));
    });
    connect(down, &QAction::triggered, this, [this, scope, folderId]() {
        if (folderScopeIs(scope))
            reportFolderResult(m_folders->moveFolder(folderId, +1));
    });
    connect(sortAz, &QAction::triggered, this, [this, scope]() {
        if (folderScopeIs(scope))
            reportFolderResult(m_folders->sortFoldersByName());
    });
    connect(del, &QAction::triggered, this, [this, scope, folderId]() {
        if (folderScopeIs(scope))
            reportFolderResult(m_folders->deleteFolder(folderId));
    });

    // The painter hands over the click's real global position. The cursor is only
    // the fallback for a coordinate that is not a number.
    const QPoint at = (qIsFinite(globalX) && qIsFinite(globalY))
        ? QPointF(globalX, globalY).toPoint()
        : QCursor::pos();
    menu->popup(at);
}

void MainWindow::openNewChatDialog()
{
    // Talk 24 preset picker appears only when the server advertises it; on
    // anything older the dialog is byte-for-byte the 0.64 experience.
    auto *dlg = new NewChatDialog(
        m_api,
        m_auth && m_auth->supportsConversationPresets(),
        m_auth && m_auth->hasCapability(QStringLiteral("conversation-creation-all")),
        this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    connect(dlg, &QDialog::accepted, this, [this, dlg]() {
        const QString token = dlg->createdToken();
        if (token.isEmpty()) return;
        const bool voiceRoom =
            dlg->createdPreset() == QLatin1String("voiceroom");
        // Refresh the sidebar so the new room appears, then open it once the
        // conversation row is known to the model.
        m_conversations->refresh();
        QTimer::singleShot(300, this, [this, token, voiceRoom]() {
            openConversation(token);
            // A voice room the user JUST created must drop straight into the
            // call. The generic auto-join in onConversationSelected cannot do
            // it here: it reads `attributes` out of the conversation model,
            // and the refresh above may not have landed yet, so the room reads
            // as attributes=0. We know the preset first-hand, so join directly
            // — still latched and still refusing to interrupt an existing call.
            if (!voiceRoom || m_autoJoinedVoiceRooms.contains(token))
                return;
            if (!m_callManager->callToken().isEmpty())
                return;
            m_autoJoinedVoiceRooms.insert(token);
            qInfo() << "created voice room" << token << "— joining call";
            startVoiceCall(token);
        });
    });
    dlg->exec();
}

void MainWindow::createNewTopic()
{
    if (m_activeConvToken.isEmpty() || !m_messages) return;
    m_topicPullToken.clear();   // the user is starting a topic here (#182)

    QDialog dlg(this);
    dlg.setWindowTitle(tr("New topic"));
    dlg.setMinimumWidth(380);
    PainterTheme th(m_themeId, m_fontScale);
    auto hx = [](const QColor &c){ return c.name(QColor::HexRgb); };
    dlg.setStyleSheet(QStringLiteral(
        "QDialog { background: %1; color: %2; }"
        "QLabel { color: %2; }"
        // Eyebrow values converged onto AppStyle's role="eyebrow" idiom
        // (font-size:11px, weight:600, inkMuted/%8) -- this dialog keeps its
        // own bare `QLabel{color:%2}` rule, which wins over an app-wide
        // QLabel[role] selector for a label in this dialog by Qt's QSS
        // origin precedence (a widget's own sheet beats the app sheet
        // regardless of selector specificity), so the
        // ID-selector delivery stays local; only the values converge.
        "QLabel#eyebrow { color: %8; font-size: 11px; font-weight: 600; }"
        "QLineEdit { background: transparent; border: none;"
        "  border-bottom: 1px solid %4; padding: 8px 0; color: %2;"
        "  font-size: 18px; font-weight: 500; }"
        "QLineEdit:focus { border-bottom-color: %5; }"
        "QPushButton { background: transparent; color: %3; border: none;"
        "  padding: 8px 14px; font-size: 12px; letter-spacing: 1px;"
        "  text-transform: uppercase; font-weight: 600; }"
        "QPushButton:hover { color: %2; }"
        // Radius/padding/hover/pressed converged onto AppStyle's
        // variant="primary" (accent fill, control-ink text, 8px control
        // radius, 8px 18px, accentHi hover, darker-on-press) -- this dialog
        // can't reach that app-wide rule: its own QPushButton{}/#primary
        // rules above win by Qt's QSS origin precedence (a widget's own
        // sheet beats the app sheet regardless of selector specificity), so
        // the VALUES converge here instead of the delivery -- per the spec's
        // own fallback: "converge the values even where the delivery
        // mechanism must stay bespoke."
        "QPushButton#primary { background: %5; color: %6; border-radius: 8px;"
        "  padding: 8px 18px; }"
        "QPushButton#primary:hover { background: %9; }"
        "QPushButton#primary:pressed { background: %10; }"
        "QPushButton#primary:disabled { background: %7; color: %8; }"
    ).arg(hx(th.bgPrimary), hx(th.textPrimary), hx(th.textSecondary), hx(th.divider),
          hx(th.accent), hx(th.inkOn(th.accent)), hx(th.bgSurface), hx(th.textMuted),
          hx(th.accent.lighter(115)))
     .arg(hx(th.accent.darker(115))));
    auto *lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(20, 18, 20, 16);
    lay->setSpacing(10);
    auto *eyebrow = new QLabel(tr("TOPIC NAME"), &dlg);
    eyebrow->setObjectName("eyebrow");
    lay->addWidget(eyebrow);
    auto *input = new QLineEdit(&dlg);
    input->setPlaceholderText(tr("e.g. Design review"));
    lay->addWidget(input);
    lay->addSpacing(6);
    auto *row = new QHBoxLayout();
    row->addStretch();
    auto *cancel = new QPushButton(tr("Cancel"), &dlg);
    auto *create = new QPushButton(tr("Create topic"), &dlg);
    create->setObjectName("primary");
    create->setEnabled(false);
    create->setDefault(true);
    row->addWidget(cancel);
    row->addWidget(create);
    lay->addLayout(row);

    connect(input, &QLineEdit::textChanged, &dlg, [input, create]() {
        create->setEnabled(!input->text().trimmed().isEmpty());
    });
    connect(cancel, &QPushButton::clicked, &dlg, &QDialog::reject);
    connect(create, &QPushButton::clicked, &dlg, &QDialog::accept);
    connect(input, &QLineEdit::returnPressed, &dlg, [&dlg, create]() {
        if (create->isEnabled()) dlg.accept();
    });

    if (dlg.exec() != QDialog::Accepted) return;

    const QString title = input->text().trimmed();
    const QString token = m_activeConvToken;
    // Seed message — shows up as the first visible message in the new topic.
    // Keep it short and recognizable so no one wonders where it came from.
    const QString seed = QStringLiteral("\U0001F4CC  ") + title;
    // Where the read marker stands before the seed message moves it (holdBackAfterOwnPost).
    int markerBefore = 0;
    const quint64 postTicket = m_messages ? m_messages->beginOwnPost(token, &markerBefore) : 0;

    // Single-call thread creation: Talk's POST /chat/{token} accepts a
    // `threadTitle` form field; when non-empty (and replyTo == 0), the
    // server creates a new thread rooted at the message in the same call.
    // Earlier 0.40.x cuts split this into send + a separate setThreadTitle
    // PUT/POST that DOES NOT EXIST in Talk v23.0.4 (all 4 fallback shapes
    // return 998 Invalid query), so the seed-message-as-topic actually
    // shipped as a plain chat line with no thread metadata.
    m_api->sendChatMessage(token, seed, this,
        [this, token, messageId_title = title, markerBefore, postTicket](bool ok, int messageId, const QString &err) {
            if (m_messages)
                m_messages->ownPostDone(token, postTicket);
            if (!ok || messageId <= 0) {
                QMessageBox::warning(this, tr("Couldn't create topic"),
                    err.isEmpty() ? tr("The server refused the seed message.")
                                  : err);
                return;
            }
            // Starting a topic is talking in the chat (this send does not go through the message
            // model), so an archived chat comes back out of the archive.
            if (m_conversations)
                m_conversations->unarchiveIfArchived(token);
            // The seed message, the new topic's first, moved the room's read marker to it:
            // back below anything not seen yet in another topic. Whatever room is open by now.
            if (m_messages)
                m_messages->holdBackAfterOwnPost(token, messageId, markerBefore, messageId);
            // User may have switched rooms while the create was in flight —
            // don't yank them into a topic on a different room.
            if (m_activeConvToken != token) return;
            m_threads->refresh();
            openThread(messageId, messageId_title);
        },
        title);
}

void MainWindow::openConversationInfo()
{
    if (m_activeConvToken.isEmpty()) return;
    // Pull roomType + my participant role from the conversation list model.
    int roomType = 0;
    int myType = RoomParticipant::User;
    QString name;
    // The room's CURRENT description, so the dialog can show it rather than an
    // empty box. A literal QString() was passed here before 0.65.3, so a
    // moderator opening Info on a room that HAS a description saw a blank
    // field and could only overwrite it blind -- the only thing stopping a
    // silent wipe was the dialog's isModified() guard.
    QString description;
    for (int i = 0; i < m_conversations->rowCount(); ++i) {
        QModelIndex idx = m_conversations->index(i, 0);
        if (idx.data(ConversationListModel::TokenRole).toString() == m_activeConvToken) {
            roomType = idx.data(ConversationListModel::TypeRole).toInt();
            name     = idx.data(ConversationListModel::DisplayNameRole).toString();
            description = idx.data(ConversationListModel::DescriptionRole).toString();
            const auto v = idx.data(ConversationListModel::ParticipantTypeRole);
            if (v.isValid()) myType = v.toInt();
            break;
        }
    }
    auto *dlg = new ConversationInfoDialog(m_api, m_activeConvToken,
                                           name, description,
                                           roomType, myType, this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    // Must be set BEFORE the participant fetch returns — populateParticipants
    // reads it while building each row.
    dlg->setShiftStatus(m_auth->slot().isEmpty() ? m_shiftStatus : nullptr);
    connect(dlg, &ConversationInfoDialog::personCardRequested,
            this, &MainWindow::showPersonCard);
    // Dial-in details, if this room has SIP. Nothing shows on a server with no
    // SIP bridge, which is every room on ours today.
    dlg->setSipInfo(m_conversations->sipEnabledForToken(m_activeConvToken),
                    m_conversations->attendeePinForToken(m_activeConvToken));
    {
        // Talk 25: what kind of room it is and what the server will refuse in it.
        ConversationInfoDialog::Talk25State st;
        Conversation rc;
        if (m_conversations->conversationForToken(m_activeConvToken, &rc)) {
            const qint64 retention = m_auth ? m_auth->configInt(QStringLiteral("conversations"),
                                                                QStringLiteral("retention-classified"), 0) : 0;
            st.attributes = rc.attributes;
            st.canLeave = rc.canLeave;
            st.canDelete = rc.canDelete;
            st.objectType = rc.objectType;
            st.classifiedDeleteAt = talq::classifiedDeleteAt(rc.objectType.toStdString(),
                                                             rc.lastActivity, retention);
            st.classifiedRetentionDays = int((retention + 86399) / 86400);
        }
        st.canPreserve = m_auth && m_auth->capabilities().supportsPreserve();
        st.canKeep = m_auth && m_auth->capabilities().supportsUnbind();
        dlg->setTalk25State(st);
    }
    connect(dlg, &ConversationInfoDialog::roomChanged, this, [this]() {
        m_conversations->refresh();
        // A name/picture change from the info dialog must drop the cached
        // avatars so a NEW group picture shows immediately. Otherwise the
        // painters' 15-min avatar TTL keeps the old picture until the next
        // window-focus refresh (the focus handler does this same trio). No
        // HTTP cache exists, so the background re-fetch returns the fresh image.
        if (m_sidebar)     m_sidebar->invalidateAvatars();
        if (m_header)      m_header->invalidateAvatars();
        if (m_chatPainter) m_chatPainter->invalidateAvatars();
        if (m_home)        m_home->forgetPictures();
    });
    connect(dlg, &ConversationInfoDialog::roomDeleted, this,
            [this, infoToken = m_activeConvToken]() {
        // Left or deleted: a recording started here has nowhere to go. Discarded BEFORE Home, which
        // would otherwise send it, because the list still holds the room until the refresh lands.
        if (m_recorder && m_recorder->isRecording() && m_voiceStart.token == infoToken)
            discardVoiceRecordingRoomGone();
        m_conversations->refresh();
        // Drop the user back to Home — the room they were viewing is gone.
        emit m_sidebar->homeRequested();
        // Going Home has just saved the room's unsent text as its draft (the
        // list still holds the room until the refresh above lands). There is
        // nowhere to send it now; drop it here rather than wait for that
        // refresh, which may fail and would leave the draft blocking the
        // automatic install.
        m_composerDrafts.remove(infoToken);
    });
    dlg->exec();
}

void MainWindow::ensureSettingsDialog()
{
    if (m_settingsDialog) return;
    // First-open only (the dialog is cached hereafter). Time the tab construction
    // so a >1s "Settings is slow to appear" can be attributed to build vs the
    // show-path device opens (which are deferred past the paint in showEvent).
    QElapsedTimer _ctor; _ctor.start();
    m_settingsDialog = new SettingsDialog(
        m_deviceManager, m_notifications, m_appSettings, m_auth, this);
    if (_ctor.elapsed() > 120)
        qInfo() << "SettingsDialog: first-open construction took" << _ctor.elapsed() << "ms";
    // 0.60.2 (2026-07-13 field RCA) — ONE BackgroundEngine process-wide: the
    // dialog's live preview reuses CallManager's engine instead of building a
    // second (second ONNX session + GL stack, ~10-20 MB; the field log showed
    // both "ONNX Runtime session ready" lines 1 ms apart from one click).
    // Must run before the dialog is first shown so syncBgPreview() never hits
    // its construct-a-private-engine fallback.
    m_settingsDialog->setSharedBackgroundEngine(m_callManager->backgroundEngine());
    m_settingsDialog->setCtiService(m_cti);
    m_settingsDialog->setEntryController(m_entries.data());
    // The Settings live background preview opens a SECOND camera consumer. During
    // a call the publisher already holds the (exclusive, Windows MF) camera, so
    // the preview must not open the device or it steals it and wedges the in-call
    // video (a field tester, 0.52.16). Seed the dialog's call-active flag for the current
    // state and keep it live — a call can start/end while Settings is open.
    m_settingsDialog->setCallActive(m_callManager->state() != CallManager::Idle);
    connect(m_callManager, &CallManager::stateChanged, m_settingsDialog, [this]() {
        if (m_settingsDialog)
            m_settingsDialog->setCallActive(m_callManager->state() != CallManager::Idle);
    });
    connect(m_settingsDialog, &SettingsDialog::closeBehaviorChanged,
            this, [this](CloseBehavior::Mode mode) { m_closeBehavior = mode; });
    connect(m_settingsDialog, &SettingsDialog::linkPreviewsChanged,
            this, [this](bool enabled) {
                m_linkPreviews = enabled;
                if (m_chatPainter)
                    m_chatPainter->setLinkPreviewsEnabled(enabled);
            });
    connect(m_settingsDialog, &SettingsDialog::themeIdChanged,
            this, [this](int id) {
                applyThemeId(static_cast<PainterTheme::Theme>(id));
            });
    connect(m_settingsDialog, &SettingsDialog::interfaceScaleChanged,
            this, [](double z) { talq::zoom::apply(z); });
    connect(m_settingsDialog, &SettingsDialog::topicViewChanged, this, [this]() {
        applyTopicView();
        noteSettingsChange("topic_view");
    });
    connect(m_settingsDialog, &SettingsDialog::accountViewChanged, this, [this]() {
        placeAccounts();
        noteSettingsChange("account_view");
    });
    connect(m_settingsDialog, &SettingsDialog::chatListModeChanged, this, [this]() {
        m_listByHand.reset();
        applyTopicView();
        noteSettingsChange("chat_list");
    });
    connect(m_settingsDialog, &SettingsDialog::chatPatternChanged,
            this, [this](const QString &id) {
                applyChatPattern(id, /*fromSync*/ false);
            });
    connect(m_settingsDialog, &SettingsDialog::checkForUpdatesRequested,
            this, [this]() {
        if (m_updateChecker) m_updateChecker->checkNow();
    });
    // 0.52.14 — manual "Update now": check immediately AND install as soon as the
    // download lands (skip the idle countdown; the no-restart-during-call gate in
    // maybeLaunchPendingInstaller still applies). m_updateNowChecking gates the
    // "You're up to date" fallback if no newer version turns up.
    connect(m_settingsDialog, &SettingsDialog::updateNowRequested,
            this, [this]() {
        if (!m_updateChecker) {
            if (m_settingsDialog) m_settingsDialog->setUpdateNowStatus(tr("Updates are not available in this build"));
            return;
        }
        if (!m_pendingInstallerPath.isEmpty()) {
            // A download already completed and is just waiting — install it
            // directly (maybeLaunchPendingInstaller respects the no-restart-during-
            // call gate). 0.53.2 — flag it explicit so the post-call grace is skipped:
            // the user just clicked Update now, they want it installed.
            // It stops being automatic (or cancelled): stop the countdown and
            // take its buttons down, as the banner's own Install now does, so a
            // click on a leftover "Install now" cannot restart the download and
            // turn this back into an automatic install.
            m_autoInstallActive = false;
            m_autoInstallTick.stop();
            m_updateInstallBtn->hide();
            m_updateLaterBtn->hide();
            m_updateWhatsNewBtn->hide();
            m_installKind = talq::kindAfterExplicitInstall(m_installKind);
            m_explicitInstallRequested = true;
            if (m_settingsDialog) m_settingsDialog->setUpdateNowStatus(tr("Installing update…"));
            maybeLaunchPendingInstaller();
            return;
        }
        m_userWantsImmediateInstall = true;
        m_updateNowChecking = true;
        m_updateChecker->checkNow();
        // Fallback feedback: if no updateAvailable arrives, report up-to-date.
        QTimer::singleShot(9000, this, [this]() {
            if (!m_updateNowChecking) return;          // updateAvailable already handled it
            m_updateNowChecking = false;
            m_userWantsImmediateInstall = false;
            if (m_settingsDialog) m_settingsDialog->setUpdateNowStatus(tr("You’re up to date"));
        });
    });
    // #20 — live-apply Background section changes during a call.
    connect(m_settingsDialog, &SettingsDialog::backgroundSettingsChanged,
            m_callManager, &CallManager::applyBackgroundSettings);
    // Folder sync's row. The dialog is built once and cached (the early return
    // above), so each of these is connected exactly once. The dialog never touches
    // QSettings or the controller: the switch key is written here, and only here.
    connect(m_settingsDialog, &SettingsDialog::folderSyncToggled, this, [this](bool on) {
        if (m_folderSyncStopped)
            return;   // stopped for a quit: no enable/disable, no key write, no push
        if (m_folderSync) {
            if (on) {
                // The old refusal goes BEFORE enable(): enable() can answer at once
                // (marker present, or nothing to sync), and that answer must stay.
                onFolderSyncSwitchEvent(talq::FolderSyncSwitchEvent::ToggledOn);
                m_folderSync->enable();   // enabled=true only once it answers true (D28)
            } else {
                onFolderSyncSwitchEvent(talq::FolderSyncSwitchEvent::ToggledOff);   // false, BEFORE disable()
                m_folderSync->disable();
            }
        }
        // D35: the truth, whatever happened, or the box stays where the finger left it.
        pushFolderSyncUi();
    });
    connect(m_settingsDialog, &SettingsDialog::folderSyncNowRequested, this, [this]() {
        if (m_folderSyncStopped)
            return;   // stopped for a quit: nothing is started
        if (m_folderSync)
            m_folderSync->syncNow();   // the controller judges the in-flight guard and the pauses
        pushFolderSyncUi();
    });
    pushFolderSyncUi();   // the row's first real state (it is built disabled and empty)
    // Settings sync's row (#67), on the same terms: the switch key is written here, and only here
    // (and in the refusal slot in the constructor).
    connect(m_settingsDialog, &SettingsDialog::settingsSyncToggled, this, [this](bool on) {
        if (m_folderSyncStopped)
            return;   // stopped for a quit: no enable/disable, no key write
        if (m_settingsSync && m_settingsSync->isAttached()) {
            const QString key = talq::settingssync::enabledKey(m_settingsSyncScope);
            if (on) {
                m_settingsSyncRefusal.clear();
                if (!key.isEmpty())
                    m_settings.setValue(key, true);
                m_settingsSync->enable();   // a first contact at once; 401/403 puts it back off
            } else {
                if (!key.isEmpty())
                    m_settings.setValue(key, false);   // BEFORE disable()
                m_settingsSync->disable();
            }
        }
        pushSettingsSyncUi();   // the truth, whatever happened
    });
    connect(m_settingsDialog, &SettingsDialog::settingsSyncNowRequested, this, [this]() {
        if (m_folderSyncStopped)
            return;
        if (m_settingsSync)
            m_settingsSync->syncNow();   // the controller judges the in-flight guard and the pauses
        pushSettingsSyncUi();
    });
    // "Send debug log" (#193): the click goes to the sender, which says what to show.
    connect(m_settingsDialog, &SettingsDialog::sendDebugLogRequested, m_debugLog, [this](const QString &note) { m_debugLog->send(note); });
    pushDebugLogUi();
    // The incoming ringtone has one writer, the Settings combo.
    connect(m_settingsDialog, &SettingsDialog::incomingRingtoneChanged, this,
            [this](const QString &) { noteSettingsChange("ringtone"); });
    // The call background (#225): the Background tab's mode, picture, "Choose your own" and
    // "Remove from grid" (the blur strength is not synced and does not nudge). The call window's
    // Background menu nudges through CallWindow::backgroundPicked (wired where it is made).
    connect(m_settingsDialog, &SettingsDialog::callBackgroundPicked, this,
            [this]() { noteSettingsChange("call_background"); });
    pushSettingsSyncUi();
}

void MainWindow::openSettings()
{
    ensureSettingsDialog();
    m_settingsDialog->refresh();
    // After refresh(), which does not touch the row, and with the time of THIS open:
    // a cached dialog would otherwise show another account's or yesterday's line.
    pushFolderSyncUi();
    pushSettingsSyncUi();
    pushDebugLogUi();
}

void MainWindow::openSettingsToBackgrounds()
{
    openSettings();
    m_settingsDialog->selectBackground();
    m_settingsDialog->exec();
}

void MainWindow::openSettingsToPhone()
{
    openSettings();
    m_settingsDialog->selectPhone();
    m_settingsDialog->exec();
    refreshHome();   // it may be linked now
}

void MainWindow::updateWindowTitle()
{
    QString t =
        talq::appDisplayName()
        + QLatin1Char(' ') + QApplication::applicationVersion();
#ifdef TALQ_PRERELEASE
    t += QStringLiteral(" — PRE-RELEASE");
#endif
    if (talq::profile::kSideBySide)
        t += QStringLiteral(" — TEST (side by side)");
    setWindowTitle(t);
}

void MainWindow::applyOrgLook()
{
    updateWindowTitle();
    Organisation *org = Organisation::instance();
    const bool active = org && org->isActive();
    if (m_home) {
        const QString codename = QString::fromLatin1(talq::codename());
#ifdef TALQ_PRERELEASE
        const QString version = tr("TalQ %1 beta").arg(QApplication::applicationVersion());
#else
        const QString version = tr("TalQ %1").arg(QApplication::applicationVersion());
#endif
        m_home->setIdentity(org ? org->logo() : QPixmap(QStringLiteral(":/logo.png")), active ? org->displayName() : QString(),
                            codename.isEmpty() ? version : version + QStringLiteral(" \u201C") + codename + QStringLiteral("\u201D"));
    }
}

void MainWindow::runPeopleSearch()
{
    const QString q = m_searchField ? m_searchField->text().trimmed() : QString();
    const quint64 gen = ++m_peopleGen;
    if (q.size() < 2 || !m_api || m_sidebar->squeezed()) {
        m_sidebar->setPeople({});
        return;
    }
    m_api->searchNcUsers(q, this, [this, gen](bool ok, const QVector<NcUser> &users) {
        if (gen != m_peopleGen)
            return;   // a newer search is on its way
        const QSet<QString> partners = m_conversations->oneToOnePartnerIds();
        const QString self = m_auth ? m_auth->userId() : QString();
        QVector<SidebarPainter::Person> people;
        if (ok) {
            for (const NcUser &u : users) {
                if (u.source != QLatin1String("users") || u.id == self || partners.contains(u.id))
                    continue;
                people.append({u.id, u.displayName.isEmpty() ? u.id : u.displayName});
                if (people.size() == 5)
                    break;
            }
        }
        m_sidebar->setPeople(people);
    });
}

void MainWindow::startChatWith(const QString &userId)
{
    if (!m_api || m_startingChatWith == userId)
        return;   // already on its way: a repeated click must not start it twice
    m_startingChatWith = userId;
    const QString search = m_searchField->text();
    // A one-to-one chat that already exists is answered with that chat.
    m_api->createRoom(1, QString(), userId, this,
        [this, userId, search](bool ok, const QString &token, const QString &error) {
            if (m_startingChatWith == userId)
                m_startingChatWith.clear();
            if (!ok || token.isEmpty()) {
                // Only over the search the click came from, and not after a logout.
                if (m_chatMode && m_searchField->text() == search)
                    m_sidebar->setPeopleNotice(error.isEmpty() ? tr("The chat could not be started.") : error);
                return;
            }
            m_sidebar->setPeople({});
            m_searchField->clear();
            m_conversations->refresh();
            QTimer::singleShot(300, this, [this, token]() { openConversation(token); });
        });
}
