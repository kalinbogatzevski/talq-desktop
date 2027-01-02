#pragma once

#include <QMainWindow>
#include <optional>
#include <QVector>
#include <QPixmap>
#include <QPointer>
#include <functional>
#include <QSet>
#include <QStackedWidget>
#include <QLineEdit>
#include <QSettings>
#include <QShortcut>
#include <QLabel>
#include <QPushButton>
#include <QSplitter>
#include <QElapsedTimer>
#include <QTimer>
#include "core/Accounts.h"
#include "core/ConversationTagLogic.h"
#include "core/FolderLogic.h"
#include "core/FolderSyncNotices.h"
#include "core/SettingsSyncLogic.h"
#include "core/UpdateInstallGatePolicy.h"
#include "core/VoiceRoomPolicy.h"
#include "painter/PainterTheme.h"
#include "ui/CloseBehavior.h"

class ApiClient;
class AuthManager;
class ConversationListModel;
class MessageListModel;
class ThreadListModel;
class NotificationManager;
class PushClient;
class SignalingClient;
class MediaDeviceManager;
class CallManager;
class UserStatusManager;
class DebugMonitor;
class AppSettings;
class FolderStore;
class FolderSyncController;
class SettingsSyncController;
class DebugLogSender;
class QActionGroup;

namespace talq {
class CallHistory;
class CallLog;
class HomeScene;
enum class FolderSyncSwitchEvent;   // core/FolderSyncUiLogic.h
}

class ChatPainter;
class SidebarPainter;
class HeaderPainter;
class TopicListPanel;
class ComposerWidget;
class LoginWidget;
class CallWindow;
class IncomingCallCard;
class SettingsDialog;
class StatusPopover;
class StatusDot;
class SelectionBarWidget;
class ImageViewerDialog;
class VideoPlayer;
class VideoSurface;
class VideoWindow;
class ImageClipboard;
class AudioPlayer;
class VoiceRecorder;
class QScrollArea;
class QGridLayout;
class UpdateChecker;
class CtiService;
class QProgressBar;
class QMenu;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    // Exposed so main.cpp can surface CTI status as a toast. Without this the
    // "your device is no longer authorised" message is emitted to a signal
    // whose only receiver lives inside the lazily-constructed SettingsDialog,
    // so an agent who never opens Settings is told nothing at all and simply
    // stops getting call pop-ups.
    class CtiService *ctiService() const { return m_cti; }
    IncomingCallCard *incomingCallCard() const { return m_ringCard; }
    class ShiftStatusService *shiftStatus() const { return m_shiftStatus; }

    explicit MainWindow(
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
        QWidget *parent = nullptr
    );
    ~MainWindow() override;

    void restoreFromTray();
    // Another signed-in account into this window (core/Accounts.h). openToken: the chat to open there.
    // False: not now, and the user was told why.
    bool changeAccount(const QString &slot, const QString &openToken = {});
    void setBackgroundAccounts(class BackgroundAccounts *accounts);
    void openConversation(const QString &token);
    // The ways in to the server (#185; core/EntryController.h), owned by main(): the
    // Home screen's SERVER tile names the door in use and lists every way in in its
    // tooltip, and Settings shows "Connected through <host>". Nothing changes for an
    // account without doors.
    void setEntryController(class EntryController *entries);
    // A failure in the background that nothing on screen shows: a silent
    // notification, or the in-window toast when that is not shown
    // (notifications off, Do Not Disturb). Never a sound.
    void quietNotice(const QString &title, const QString &text);

    // The layout of the chat page: the chat list, the topics, the messages.
    // The chat list as pictures and counters only, and that state applied to the widgets.
    void setSidebarSqueezed(bool on);
    void showSidebarSqueezed(bool rail);
    void glideTo(bool rail, bool column, int list, int topics);   // the same change, animated
    void endGlide();
    // The list as icons opens over the topics and the messages while the mouse is on it.
    void showListLooks(bool rail);       // the widgets of the one or the other, whatever the width
    void placeSidebar();                 // over its pane of the splitter, wider while it is open
    void openList(bool open);
    void checkListPeek();                // m_peekTimer: is the mouse on it?
    void dropListFade();
    // The folders beside the list while it is icons.
    bool folderStripWanted() const;
    int  railWidth() const;              // the icons, and the folders beside them
    void refreshFolderStrip();
    // Where the own picture, "new chat", the settings and the pin stand: above the whole list. Beside the folders'
    // strip the picture and the settings are on it, and the list has a title; without one the settings are at the
    // icons' foot.
    void arrangeHeader();
    void nameChatList(bool rail);            // the title beside the strip: whose chats these are
    void endListPeek();                  // at once: the layout itself changes
    int fullSidebarWidth() const;
    // Bar or column for the open chat's topics (core/TopicView.h). Called again when the window or the
    // chat list changes width: the column gives way to the bar when the messages would get too narrow.
    void applyTopicView();
    void setTopicColumnWanted(bool column);
    // The open chat's topics to the chat list, when they are shown there (else none).
    void pushTopicsToList();
    bool topicsInList() const;
    void topicPicked(int threadId, const QString &title);
    void showFollowedTopics();
    void openTopicList();                  // Ctrl+T
    void goToUnreadTopic(int direction);   // Alt+Shift+Down / Up

    // Accessors for DebugMonitor instrumentation
    ChatPainter *chatPainter() const { return m_chatPainter; }
    SidebarPainter *sidebar() const { return m_sidebar; }

protected:
    void closeEvent(QCloseEvent *event) override;
    void moveEvent(QMoveEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;   // hide status popover on minimize
    void hideEvent(QHideEvent *event) override;  // hide status popover with window
    void showEvent(QShowEvent *event) override;  // re-assert taskbar unread badge on (re)show
    bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) override;  // catch TaskbarButtonCreated → re-apply overlay
    bool eventFilter(QObject *obj, QEvent *event) override;

private slots:
    void onUpdateReadyToLaunch(const QString &installerPath);
    void maybeLaunchPendingInstaller();
    // 0.40.15 — opens (or builds) SettingsDialog and switches to the
    // Audio & Video tab (the home of the blur slider + image picker).
    // Triggered from CallWindow's "Open background settings…" menu.
    void openSettingsToBackgrounds();
    void openSettingsToPhone();

private:
    // Tell ShiftStatusService which colleagues are on screen. Cheap and
    // idempotent -- the service dedupes, clamps and skips anything still
    // fresh, so calling it on every list refresh costs nothing.
    void observeShiftUsers();

    // 0.40.15 — lazy-build SettingsDialog with all the connections the
    // sidebar button used to set up inline. Shared by the button and by
    // openSettingsToBackgrounds so the wiring can't drift.
    void ensureSettingsDialog();
    // 0.40.2 —fires every few seconds while an update is staged AND
    // auto-install-on-idle is enabled. Reads the system idle counter,
    // checks the hard gates (talq::autoInstallBlocked: call and post-call
    // grace, unsent work, upload), updates the banner text/countdown, and
    // finally calls maybeLaunchPendingInstaller once the user has been idle
    // for the configured window.
    void onUpdateAutoInstallTick();
    // Log (only) which install gates are closed, when that set changes -- the one record of why an
    // automatic install is waiting. See UpdateInstallGatePolicy.h closedGateNames().
    void noteInstallGateChange(const talq::InstallGateInputs &gates);
    // The send outbox with each message's room looked up in the conversation list
    // (talq::outboxHoldsInstall decides which of them hold the install).
    QVector<talq::OutboxMessage> outboxForInstallGate() const;
    // Everything the install decisions in UpdateInstallGatePolicy.h look at,
    // gathered in one place so the call-state handler, the countdown tick and
    // the launch itself can never judge the same moment differently. Not const: it
    // also keeps since when each thing has held the install, lets one past its
    // ceiling go and logs that once (UpdateInstallGatePolicy.h, "Ceilings").
    talq::InstallGateInputs installGateInputs();
    // Shows the countdown banner (Install now / Cancel auto-install), resets
    // the one-minute notification and the idle anchor, and starts the tick.
    void startAutoInstallCountdown();
    // Hands a pending AUTOMATIC install back to the idle countdown. A no-op
    // while the countdown is already running, so a call-state change in the
    // middle of it cannot re-arm the notification or reset the wait.
    void resumeAutoInstallCountdown();
    // Abandons the waiting installer for a download that replaces it (a newer
    // version, or the re-download after a failed launch): deletes its file,
    // moves its kind and explicit flag to m_replacedInstall, and stops the
    // countdown, the grace timer and a call deferral.
    void replaceWaitingInstaller();
    // Saves (or removes) the open conversation's unsent text in
    // m_composerDrafts and drops any edit/reply state. Called whenever the
    // open conversation is left: for another conversation, or for Home.
    void stashComposerDraftOnLeave();
    // Tokens of every conversation in the list, archived ones included.
    QSet<QString> listedConversationTokens() const;

private:
    void buildChatPage();
    void buildLoginPage();
    void switchToChat();
    void switchToLogin();
    void addAccount();
    void showAccountsMenu(const QPoint &globalPos);
    bool pickAccount(const QString &slot);   // true: it is on screen, or on its way
    void signInAccount(bool again);
    void offerSignInAgain(const QString &slot);
    void closeAccountDialogs();
    void refreshAccounts();                  // who there is and what is unread: the column, the dot on the own picture
    void placeAccounts();                    // the column, or the menu: the choice, and whether it fits
    bool accountsInMenu() const;             // two or more, and neither column nor tabs
    void applyTogether();                    // the chats of all accounts in the list, or only the one's on screen
    void showTogether(bool all);
    void setAccountView(talq::accounts::View view);
    void showAccountIdentity();              // the name and picture of the account that is being changed to
    void applyShiftAccount();
    void closeOpenChat();
    void onConversationSelected(const QString &token, const QString &name,
                                 const QString &userId, int convType,
                                 const QString &userStatus,
                                 const QString &statusMessage,
                                 const QString &statusIcon);
    void saveWindowState();
    void restoreChatGeometry();
    void applyDarkPalette();
    void applyFontScale(qreal scale);
    void applyTheme(bool dark);     // compat shim: dark→Vivid, light→Paper
    // real path: set+persist+propagate. fromSync: a value settings sync brought from another
    // device: no toast, not a local change, and stored even when already in effect (M5b).
    void applyThemeId(PainterTheme::Theme t, bool fromSync = false);
    void openThread(int threadId, const QString &title);
    void closeThread();
    void updateTopicMode(bool active);
    // #182: the room the chat list was just clicked on may still move to the topic holding its
    // oldest unread message (core/TopicOpenPolicy.h) once its topic list answers.
    void maybeOpenUnreadTopic(const QString &token, bool scanOk);
    void loadProfileAvatar(QLabel *avatarLabel);
    void openStatusPopover();
    void refreshStatusIndicator();
    void buildSearchBar(QWidget *chatCol);
    void connectPollActions();   // the composer's poll buttons; needs m_composer
    void runSearchQuery();
    void scheduleReminder(int messageId, const QDateTime &when);
    QDateTime askReminderTime();
    void openUpcomingReminders();
    void openNewChatDialog();
    // ── Talk 24 conversation tags ──
    // Fetched once per session after login and refreshed whenever the user
    // changes them. All three are no-ops unless the server advertises
    // `conversation-tags`, so nothing here fires against an older server.
    void refreshConversationTags();
    void rebuildTagFilterMenu();
    void pushTagsToSidebar();   // hands the ordered, localised list to the painter
    void openTagManager();      // rename / delete / create for custom tags
    void applyTagFilter(const QString &tagId, const QString &displayName);
    // Builds the "Tags" submenu on a conversation's right-click menu.
    void populateTagAssignMenu(QMenu *parent, const QString &token);

    // ── Sidebar folders (local to this PC and account by default; see core/FolderStore.h) ──
    // Unlike the tags above, nothing here talks to the Talk server and nothing is
    // gated on a Talk capability. The opt-in sync (m_folderSync, below) keeps a copy
    // in the user's OWN Nextcloud Files over WebDAV, never on the Talk server.
    //
    // The store is attached to ONE account at a time. The key is computed once,
    // when loggedInChanged() reports a login (the signal carries no argument: read
    // isLoggedIn()), and kept: AuthManager::logout() clears its server URL BEFORE it
    // emits loggedInChanged(), so the key cannot be rebuilt then.
    void attachFolders();
    void detachFolders();
    // Hands the store's whole state to the sidebar. Connected to the store's
    // changed(), so every attach, detach and mutation lands here exactly once.
    void pushFoldersToSidebar();
    // Chooses the grouping (None / Tags / Folders): sidebar, funnel menu check
    // and, when `persist`, Sidebar/groupMode (+ the legacy Sidebar/groupByTag).
    void applyGroupMode(int mode, bool persist);
    // Recomputes what the "Group by" submenu may offer right now: the checked
    // mode, whether Tags is available, whether "New folder..." can work, and
    // the passive folders notice. Runs when the submenu opens and after every
    // attach / detach.
    void syncGroupByMenu();
    bool tagGroupingAvailable() const;
    // "Move to folder" on a conversation's right-click menu.
    void populateFolderAssignMenu(QMenu *parent, const QString &token);
    // The right-click menu of a folder's header row.
    void showFolderHeaderMenu(const QString &folderId, qreal globalX, qreal globalY);
    // The folder actions below take the store's scope key as it was when the
    // menu / signal that started them fired. If the account changed since (a
    // logout while a dialog was open), they do nothing rather than act on the
    // next account's folders.
    bool folderScopeIs(const QString &scope) const;
    // Asks for a name and creates the folder. True when the folder now exists
    // (its id is in *outId); false when the user cancelled or it was refused
    // (the refusal has already been explained).
    bool createFolderInteractive(const QString &scope, QString *outId);
    void newFolderFromFunnel();
    void newFolderForChat(const QString &scope, const QString &token);
    void renameFolderInteractive(const QString &scope, const QString &folderId);
    // File `token` under `folderId` (empty = take it out of its folder).
    void fileChatInFolder(const QString &scope, const QString &token, const QString &folderId);
    // Says, calmly, why a folder action did not happen. Ok / Unchanged say
    // nothing. `typedName` is what the user typed, for the duplicate message
    // (shown as PLAIN text: it is whatever they typed, markup included).
    // `filing` selects the wording of "too many" (chats filed, not folders).
    void reportFolderResult(talq::FolderResult result, const QString &typedName = QString(),
                            bool filing = false);

    // The folder-sync controller's apply gate (spec D22): a remote change may be
    // applied only while no sidebar drag and no folder dialog is open. The drop
    // highlight and "is this the first folder" are both worked out before a
    // dialog or a drag starts, and a remote apply would change the folder list
    // under them. Out of line because SidebarPainter is only declared here.
    bool folderApplyAllowed() const;
    // Holds m_folderDialogDepth up for the life of the object. A scope guard,
    // never a bare ++/--: those functions have many early returns, and a dialog
    // runs its own event loop. Always NAME it: `FolderDialogDepth guard(m_folderDialogDepth);`
    // (an unnamed one is destroyed on the spot and holds nothing). Not copyable:
    // a copy would release twice.
    struct FolderDialogDepth {
        explicit FolderDialogDepth(int &depth) : m_depth(depth) { ++m_depth; }
        ~FolderDialogDepth() { --m_depth; }
        FolderDialogDepth(const FolderDialogDepth &) = delete;
        FolderDialogDepth &operator=(const FolderDialogDepth &) = delete;
    private:
        int &m_depth;
    };

    // ── Folder sync (spec docs/superpowers/specs/2026-11-03-folder-sync-design.md) ──
    // The controller (core/FolderSyncController.h) syncs and only reports facts;
    // MainWindow owns the Settings row, the switch key and every notice. Every
    // decision is a pure function in core/FolderSyncUiLogic.h (unit-tested);
    // what is here is the Qt plumbing around them.
    //
    // Builds the Settings row from the controller and the store and pushes it,
    // with the wall-clock time of this push. A no-op until the dialog exists.
    void pushFolderSyncUi();
    // Asks the notice scheduler what to do now: show the pending notice through
    // notifySilently (never notify(): it sounds when unfocused), or arm the
    // single-shot timer for the spacing that is left.
    void pumpNotices();
    // Offers `id` to the scheduler's one pending slot (it decides whether it stays).
    void raiseFolderNotice(talq::NoticeId id);
    // A fresh scheduler and a stopped timer: nothing of one account's notices
    // (episode, spacing, pending slot) carries into the next.
    void resetFolderNotices();
    // Writes the shared switch key as enabledKeyWriteFor() says and keeps the
    // refusal text as refusalTextAfter() says.
    void onFolderSyncSwitchEvent(talq::FolderSyncSwitchEvent event,
                                 const QString &reasonText = QString());
    // A quit has been asked for (D18: no network call at quit). See the .cpp.
    bool folderSyncQuitting() const;
    // The process is certain to end: flush the store, then detach the controller
    // (no network call; its timers stop and its reply is dropped). Idempotent.
    void stopFolderSyncForQuit();
    // The three Settings open sites: build the dialog if needed, refresh it,
    // then push the folder-sync row (after refresh(), with the time of THIS open).
    void openSettings();

    // ── Settings sync (#67, spec docs/superpowers/specs/2026-12-07-settings-sync-design.md) ──
    // The controller (core/SettingsSyncController.h) syncs eight settings through one hidden
    // file in the user's own Nextcloud Files; MainWindow owns the switch key, the Settings row,
    // the single writers it applies through, and the nudges every writer sends it.
    void attachSettingsSync(const QString &scopeKey);
    // Passes the application's edges of "a TalQ window is active" to the controller (its pull, push
    // and poll); moving between TalQ's own windows is no edge.
    void checkSettingsSyncFront();
    // Is the open chat really being read? (SignalingClient::setWatchedRoom)
    void updateWatchedRoom();
    QTimer m_watchTick;
    QElapsedTimer m_awaySince;   // TalQ is not the app in front; invalid while it is
    void pushSettingsSyncUi();
    // "Send debug log" (#193): what the Settings row shows, from m_debugLog.
    void pushDebugLogUi();
    // Applies values another device chose, through the same setters a pick uses (no toast, no
    // audition). Only values desktop can show ever arrive here.
    void applySyncedSettings(const talq::settingssync::LocalMap &values);
    // A local writer of one of the eight settings fired: the controller judges whether it counts.
    void noteSettingsChange(const char *key);
    // The single writers of three of the eight (the theme's is applyThemeId; the call background's is
    // talq::settingssync::storeCallBackground, called from applySyncedSettings).
    void applyChatPattern(const QString &id, bool fromSync);
    void applySortMode(int mode);
    void applyFilterMode(int mode);
    // The search row's "Unread" button and Ctrl+Shift+U: Unread on, or back to the view that
    // was on before (core/UnreadToggleLogic.h). Writes through applyFilterMode, like the menu.
    void toggleUnreadView();
    void styleUnreadButton();   // the Unread button: on, lit (unread anywhere) or plain

    void openConversationInfo();
    // Every avatar surface in the app funnels here, so the card is built and
    // wired in exactly one place and behaves identically wherever it is opened
    // from.
    void showPersonCard(const QString &actorId, const QString &actorName,
                        const QRect &anchorGlobal);
    void fetchPersonCardAvatar(const QString &actorId);
    // A person's or a group's picture, large. The header, the person card and the chat
    // list's right-click menu all come here, so the request and the viewer are built in
    // one place. `id` is a user id, or a room token when `isRoom`.
    void showPicture(bool isRoom, const QString &id, const QString &title);
    // The one picture/image viewer, created on first use.
    ImageViewerDialog *ensureImageViewer();
    void createNewTopic();
    void showWelcome();            // home
    void restyleChrome();          // re-apply theme tokens to QSS-styled chrome
    // Talk 25. Re-derives, from the open room's fields, whether the composer may
    // post (and why not) and whether the classified auto-deletion bar shows.
    // Cheap and idempotent: called when a room opens, on Home, and after every
    // room-list refresh, because a moderator can change the room under the user.
    void applyRoomGuards();
    // Tells the header whether a call is running in the open room (from the
    // room list, so it follows every list refresh) and whether calls may be
    // offered there. Joining a running call is allowed where starting one is
    // not. Called when a room opens, on Home, and after every list refresh.
    void syncHeaderCallOffer();
    void showThemeToast(const QString &name);  // brief "Theme: X" overlay
    void showToast(const QString &text);       // brief top-centre confirmation pill (1.6 s)
    // The same pill, held for `ms`. A separate name, not a default argument:
    // showToast is connected as a member-function pointer (the image viewer's
    // copyAnnouncement), which a second parameter would break.
    void showToastFor(const QString &text, int ms);

    // Decides whether the connection-health strip is shown, and what it says.
    // Cheap and idempotent, so it is safe to call from every signal that could
    // change the answer as well as from a slow poll -- the poll exists because
    // crossing the "this has gone on too long" threshold produces no signal of
    // its own.
    void refreshConnectionHealth();
    // Show/hide the offline banner + desktop-notify on server up/down.
    void onServerReachabilityChanged(bool online);

    // ── Pointers to backend (not owned) ──
    ApiClient *m_api;
    AuthManager *m_auth;
    ConversationListModel *m_conversations;
    MessageListModel *m_messages;
    ThreadListModel *m_threads;
    NotificationManager *m_notifications;
    PushClient *m_push;
    SignalingClient *m_signaling;
    MediaDeviceManager *m_deviceManager;
    CallManager *m_callManager;
    UserStatusManager *m_userStatus;
    DebugMonitor *m_debug;
    AppSettings *m_appSettings;

    // ── UI ──
    QStackedWidget *m_stack = nullptr;

    // Login page
    LoginWidget *m_loginWidget = nullptr;

    // Chat page
    QWidget *m_chatPage = nullptr;
    SidebarPainter *m_sidebar = nullptr;
    // The account's calls, in the chat list's place while the phone button is on (CallsList).
    talq::CallLog *m_callLog = nullptr;
    talq::CallHistory *m_callHistory = nullptr;
    class CallsList *m_callsList = nullptr;
    class CallsButton *m_callsBtn = nullptr;
    bool m_callsWanted = false;
    int m_openCovered = 0;                   // how far the list reached when placeSidebar() last ran
    bool m_listAsRail = false;               // as showListLooks() last drew it
    void showCalls(bool on);
    void applyCallsLook();
    void placeCallsButton();
    bool callsShown() const { return m_callsWanted && !m_listAsRail; }
    QPushButton *m_callsBack = nullptr;      // "Back to chats", in the search's place while the calls show
    void callFromList(const QString &token);
    void startVoiceCall(const QString &token);
    QLineEdit *m_searchField = nullptr;
    TopicListPanel *m_topicColumn = nullptr;   // the topics beside the messages
    TopicListPanel *m_topicPopup = nullptr;    // the same list, opened from the bar
    class TopicTabBar *m_topicTabBar = nullptr;
    HeaderPainter *m_header = nullptr;
    ChatPainter *m_chatPainter = nullptr;
    ComposerWidget *m_composer = nullptr;
    SelectionBarWidget *m_selectionBar = nullptr;
    QWidget *m_uploadBar = nullptr;
    QLabel *m_uploadLabel = nullptr;
    QWidget *m_uploadProgress = nullptr;
    QSplitter *m_splitter = nullptr;
    // Debounce for splitter-width persistence: splitterMoved fires once
    // per pixel during a drag, so we collapse to one QSettings write
    // ~250 ms after the user releases the handle. Owned by `this`.
    class QTimer *m_splitterSaveDebounce = nullptr;
    // Rate-limit window-activate user-status refresh to one fetch per
    // 5 s. Stored as milliseconds-since-epoch; 0 = "never refreshed".
    qint64 m_lastActivationStatusRefreshMs = 0;
    QWidget *m_sidebarHost = nullptr;        // the chat list's pane in the splitter, empty:
    class FolderStrip *m_folderStrip = nullptr;
    bool m_stripOn = false;                  // the layout has it (m_stripShown may still slide)
    QLabel *m_listTitle = nullptr;
    QWidget *m_listFoot = nullptr;           // Home, New chat and Settings under the icons, where there is no strip
    int  m_stripShown = 0;                   // how much of the folders' strip is out
    QTimer m_stripRefresh;
    QWidget *m_sidebarCol = nullptr;         // ...the list lies over it (placeSidebar), so it can be wider
    bool m_listOpen = false;                 // as icons, and opened under the mouse
    int  m_openWidth = 0;                    // how wide it is then; 0 = as its pane
    int  m_openShown = 0;                    // how much of that shows while it slides
    class QVariantAnimation *m_openAnim = nullptr;
    class QWidget *m_openShadow = nullptr;
    QTimer m_peekTimer;
    int  m_peekTicks = 0;
    class QWidget *m_listGrip = nullptr;     // the splitter's edge on the list's side
    bool m_listSearch = false;               // the user is at its search field: it stays open
    bool m_peekArmed = true;                 // false from the moment it became icons under the mouse until that leaves
    QLabel *m_profileNameLabel = nullptr;
    QLabel *m_profileAvatarLabel = nullptr;
    QPushButton *m_statusPill = nullptr;     // glanceable "● Online ▾" readout
    StatusDot *m_statusDot = nullptr;        // overlay on own avatar
    StatusDot *m_otherDot = nullptr;         // on it too: something unread in an account that is in the menu
    class AccountStrip *m_accountStrip = nullptr;
    class AccountTabs *m_accountTabs = nullptr;
    int m_accountCount = 0;
    QHash<QString, QPixmap> m_ownPictures;   // by account slot
    StatusPopover *m_statusPopover = nullptr;
    QWidget *m_navBox = nullptr;             // Calls, Home, New chat, Settings
    QWidget *m_profileBar = nullptr;
    QWidget *m_searchRow = nullptr;
    QPushButton *m_filterBtn = nullptr;     // sidebar sort/filter menu trigger
    QPushButton *m_unreadBtn = nullptr;     // one-tap Unread view; mirrors the filter in restyleChrome
    // The view a tap of m_unreadBtn left (SidebarPainter::FilterMode, 0 = FilterAll); "back" goes
    // there. Reset to All by every other change of the view (applyFilterMode). In memory only.
    int m_viewBeforeUnread = 0;
    QMenu *m_filterMenu = nullptr;          // themed in restyleChrome
    // Talk 24 tags. m_tags is the server's list in display order; the actions
    // are rebuilt into m_filterMenu each time that list changes, and tracked
    // so the previous batch can be removed without disturbing the static
    // Sort-by / Show sections above them.
    QVector<talq::ConversationTag> m_tags;
    QList<QAction *> m_tagFilterActions;
    // Sidebar folders. m_folders is a child of this window; m_folderScopeKey is
    // the account key captured at login (empty while detached).
    FolderStore *m_folders = nullptr;
    QString m_folderScopeKey;
    // The funnel menu's "Group by" submenu. Built once, OUTSIDE
    // rebuildTagFilterMenu() (which returns early when there are no tags and
    // deletes its actions on every tag refresh): folders are local and must be
    // reachable on a server that has no tags at all.
    QMenu *m_groupMenu = nullptr;
    QActionGroup *m_groupModeGroup = nullptr;   // None / Tags / Folders; data() = the mode
    QActionGroup *m_sortGroup = nullptr;        // Sort by; data() = SidebarPainter::SortMode
    QActionGroup *m_filterGroup = nullptr;      // Show; data() = SidebarPainter::FilterMode
    QAction *m_groupNewFolderAct = nullptr;
    // A disabled one-line notice at the bottom of that submenu (and the separator
    // above it): shown only while folders are NOT working as the user would
    // expect, so they learn it without having to try an action. Set by
    // syncGroupByMenu() from the store's read-only reason, or from
    // m_foldersLoadFailed (attach() itself failed this login).
    QAction *m_groupNoticeSep = nullptr;
    QAction *m_groupNoticeAct = nullptr;
    bool m_foldersLoadFailed = false;
    // How many folder dialogs are open right now (a name prompt, or one of
    // reportFolderResult()'s message boxes). Raised only through FolderDialogDepth;
    // read by folderApplyAllowed().
    int m_folderDialogDepth = 0;
    // Folder sync. A child of this window created right after m_folders, so Qt
    // destroys it after the store (it guards for that; ~MainWindow detaches it first).
    FolderSyncController *m_folderSync = nullptr;
    // The notice gate and its one pending slot (D40). Replaced whole on every
    // account change (resetFolderNotices). Its clock is m_noticeClock: MONOTONIC,
    // never the wall clock (D34); m_noticeTimer is the single-shot "ask again when
    // the spacing is over".
    talq::NoticeScheduler m_notices;
    QTimer *m_noticeTimer = nullptr;
    QElapsedTimer m_noticeClock;
    // The last "Not turned on: ..." answer, shown under the switch while the
    // controller is off (the Off push that follows a refusal would otherwise wipe it).
    QString m_folderSyncRefusal;
    // Set at the earliest point of the quit paths this window runs itself (see
    // folderSyncQuitting()); cleared when the window is shown again or becomes
    // active again (that quit did not happen: a cancelled Windows shutdown, a close
    // that left a call window running).
    bool m_folderSyncQuitting = false;
    // Set ONLY by stopFolderSyncForQuit(), where the process is certain to end.
    // While set, the Settings row is not pushed (it keeps what it last showed) and
    // the switch and Sync now do nothing: no enable/disable/syncNow and no write
    // of the switch key. Cleared only by a new attach (attachFolders).
    bool m_folderSyncStopped = false;
    // Settings sync (#67). A child of this window; ~MainWindow detaches it first (keeping its
    // sidecar, as a quit does). The scope is its own copy: m_folderScopeKey is cleared when the
    // folder file fails to load, and settings sync attaches anyway and needs the key at sign-out.
    SettingsSyncController *m_settingsSync = nullptr;
    QString m_settingsSyncScope;
    // The "Not turned on: ..." line after a refused first cycle, shown while the switch is off.
    QString m_settingsSyncRefusal;
    // "Send debug log" (#193). A child of this window; Settings only shows it (pushDebugLogUi).
    DebugLogSender *m_debugLog = nullptr;
    talq::HomeScene *m_home = nullptr;      // on screen while no chat is open
    QTimer m_homeTimer;
    bool m_homeListKnown = false;
    QElapsedTimer m_homeCallsDown, m_homePushDown, m_homePhoneDown;   // since when each has been away
    void refreshHome();                     // the planets, the greeting and the chats that wait
    void refreshHomeChats();
    void showReleaseNotes(const QString &markdown);
    QLabel *m_toast = nullptr;              // transient confirmation pill (showToast)
    QTimer *m_toastHideTimer = nullptr;     // restarted per toast, so a new one gets its full time
    void updateWindowTitle();
    void runPeopleSearch();
    void startChatWith(const QString &userId);
    QString m_startingChatWith;   // the user a "Start a new chat" request is on its way for
    QTimer m_peopleTimer;
    quint64 m_peopleGen = 0;
    void applyOrgLook();
    // The ONE implementation of forwarding a message. Both entry points (the
    // selection bar and the right-click menu) call this; they were separate
    // copies and fixing only one is exactly how 0.68.1 shipped a fix that did
    // nothing for the menu.
    // The ONE implementation of "put message `messageId` on screen": scroll to
    // it, fetching the surrounding history first if it is outside the loaded
    // window. Used by the search results and by clicking a reply quote.
    void jumpToMessage(int messageId);
    // The ONE implementation of opening the composer to edit a message. Both
    // entry points (up-arrow and the right-click menu) call this; they were
    // separate copies that each loaded the rendered text and so stripped the
    // formatting on save.
    void beginEditingMessage(int messageId, const QString &fallbackPlain);
    void forwardOneMessage(const QVariantMap &msg, const QString &targetToken);
    // The transcription language choices for one voice message, into `menu`:
    // Automatic, up to two used before, "Other languages…". A pick is remembered
    // for the conversation and starts the transcription with it. Both the message
    // menu and the bar's "Transcribe again" use it.
    void addTranscriptLanguageActions(QMenu *menu, const QString &token, int messageId,
                                      int fileId, bool again);
    void pickTranscriptLanguage(const QString &token, int messageId, int fileId, bool again);

    // Connection-status strip — a quiet, compact "Connecting…" bar
    // shown whenever ApiClient reports the Nextcloud server unreachable (REST
    // calls not landing). Inserted at the top of the chat column so it sits
    // above both the Home screen and an open conversation. It is purely
    // informational: it never grabs focus or disables any widget, so cached
    // chat history stays fully readable while offline.
    QWidget *m_offlineBanner = nullptr;
    QLabel  *m_offlineLabel = nullptr;
    QTimer   m_offlineAnimTimer;           // animates the trailing "…" while offline
    int      m_offlineDots = 0;

    // ── Connection-health warning strip ─────────────────────────────────
    // Separate from the offline strip on purpose. That one is deliberately
    // reassuring because REST reachability really is transient; this one exists
    // for faults that DO NOT come back on their own -- a blocked port, a policy
    // change, an account with no extension linked. Those were previously
    // invisible: the only CTI indicator lived on the Home board, which is
    // hidden the moment a conversation is opened, so a desk could sit dark for
    // days with nobody told.
    QWidget     *m_healthBanner = nullptr;
    QLabel      *m_healthLabel = nullptr;
    QPushButton *m_healthAction = nullptr;
    QPushButton *m_healthClose = nullptr;
    QTimer       m_healthPollTimer;        // re-checks the age threshold
    QElapsedTimer m_sigDownSince;          // how long signaling has been down
    QElapsedTimer m_onlineSince;           // how long ordinary web access has been up
    QString      m_healthKey;              // which fault is on screen now
    QString      m_healthDismissedKey;     // fault the user closed this session
    QSet<QString> m_healthNotifiedKeys;    // faults already notified about
    QElapsedTimer m_healthySince;          // how long nothing has been wrong
    QElapsedTimer m_pushDownSince;         // how long push has been down
    QElapsedTimer m_healthFaultSince;      // how long THIS fault has been present

    // Auto-update banner
    UpdateChecker *m_updateChecker = nullptr;
    // Screen-pop for inbound phone calls. Dormant unless the user has
    // paired a device, so an unconfigured install pays nothing for it.
    CtiService *m_cti = nullptr;
    QPointer<class EntryController> m_entries;   // #185, not owned (setEntryController)
    // Rebuilt per open, because its PARENT has to change: the conversation-info
    // dialog is application-modal, and a card parented to the window would be
    // blocked by it. QPointer because it deletes itself on close.
    QPointer<class PersonCardPopup> m_personCard;
    bool m_personCardWiredToCti = false;   // the one connection that outlives a card
    ShiftStatusService *m_shiftStatus = nullptr;
    // Talk 25: the "queued for automatic deletion" bar above the composer of a
    // classified room, with the moderator's Keep action. Hidden otherwise.
    QWidget       *m_roomNoticeBar = nullptr;
    class QLabel  *m_roomNoticeLabel = nullptr;
    class QPushButton *m_roomNoticeKeepBtn = nullptr;
    QWidget       *m_updateBanner = nullptr;
    class QLabel  *m_updateLabel = nullptr;
    QProgressBar  *m_updateProgress = nullptr;
    class QPushButton  *m_updateInstallBtn = nullptr;
    class QPushButton  *m_updateLaterBtn = nullptr;
    class QPushButton  *m_updateWhatsNewBtn = nullptr;
    class QPushButton  *m_updateCloseBtn = nullptr;
    QString        m_pendingInstallerPath;
    // Self-heal one-shot: a launch failure (AV quarantine, stale lock,
    // truncated download) triggers ONE silent re-download + retry. The
    // second failure surfaces to the user. Reset on every fresh
    // updateAvailable so a later session gets a clean two-strike budget.
    bool           m_updateRelaunchAttempted = false;
    QString        m_pendingUpdateNotes;
    // Version string of the most-recently-offered update. Used to gate
    // the self-heal one-shot reset: m_updateRelaunchAttempted only
    // resets when a NEW version arrives, not on every periodic re-emit
    // of the same manifest. Without this, an AV-quarantine environment
    // could see endless silent retries because each periodic poll
    // re-emits updateAvailable and clears the flag.
    QString        m_lastOfferedVersion;
    bool           m_updateBannerActive = false;   // true from updateAvailable until user dismisses

    // 0.40.2 —auto-install-on-idle state. The tick polls the system
    // idle counter and per-tick hard gates; one-shot for the lifetime
    // of the currently-pending installer. Cancelled when the user
    // clicks "Cancel auto-install", picks "Install now" (which bypasses
    // the gate), or dismisses the banner with Later.
    QTimer m_autoInstallTick;
    bool   m_autoInstallActive = false;
    bool   m_autoInstallCancelledForSession = false;
    // 0.52.14 — manual "Update now" (Settings). m_userWantsImmediateInstall makes
    // onUpdateReadyToLaunch skip the idle countdown (the call gate still applies);
    // m_updateNowChecking gates the "You're up to date" fallback feedback.
    bool   m_userWantsImmediateInstall = false;
    bool   m_updateNowChecking = false;
    // 0.53.2 — set by EVERY explicit user-initiated install (banner "Install now",
    // Settings "Update now"); persists through the in-call deferral + the call-end
    // retry, and makes maybeLaunchPendingInstaller SKIP the post-call grace — the
    // user asked to install, so only FULLY-AUTOMATIC installs wait out the grace.
    // Cleared on a successful launch. (m_userWantsImmediateInstall can't carry this:
    // it's cleared before the gate runs at every call site.)
    bool   m_explicitInstallRequested = false;
    // A launch the user asked for (or accepted) was deferred by a call.
    // Only such a launch is retried directly when the call ends; an automatic
    // install goes back through the countdown instead (UpdateInstallGatePolicy.h).
    bool   m_installWaitingForCall = false;
    // What kind of install m_pendingInstallerPath is. Recorded when the
    // download lands and changed only by Cancel auto-install and by an
    // explicit Install now / Update now -- never re-derived from the
    // auto-install setting, which is how a cancelled install used to launch
    // itself after a call. None whenever no installer is pending.
    talq::InstallKind m_installKind = talq::InstallKind::None;
    // The install a download in flight replaces: set by replaceWaitingInstaller
    // (a newer version offered, or the self-heal re-download), consumed when
    // that download lands, cleared when it fails or when no download follows.
    // It lives exactly as long as that download, so Later / the banner close
    // (which do not stop a download) leave it alone -- clearing it there
    // would turn a re-downloading Install now back into an idle countdown.
    talq::InstallRequest m_replacedInstall;
    // Retries a user-accepted install once the post-call grace has run out.
    // Automatic installs never use it: their countdown treats the grace as a
    // gate. Stopped by resumeAutoInstallCountdown, Cancel auto-install,
    // replaceWaitingInstaller, a landing download and every pass through
    // maybeLaunchPendingInstaller (which re-arms it only when the grace still
    // applies).
    QTimer m_postCallGraceTimer;
    // 0.40.6 — ms-since-epoch when the download landed (the moment the
    // user could realistically see the countdown banner). The tick
    // clamps the effective idle time to (now - this) so a user who was
    // already idle the whole download still gets to see the countdown
    // run, rather than the install firing on the first tick because
    // GetLastInputInfo was already past the threshold. Reset when the
    // countdown restarts, and moved later while only the post-call grace
    // blocks it (talq::countdownReadyAtAfterGrace).
    qint64 m_autoInstallReadyAtMs = 0;
    // 0.40.16 — TalQ-input idle metric. ms-since-epoch of the last
    // mouse/key/wheel event routed through our QApplication (set by
    // eventFilter). Replaces the previous GetLastInputInfo-based idle
    // gate so input that goes to OTHER apps (a browser, an IDE) no
    // longer resets the auto-install countdown. Initialised in the
    // ctor to "now" so a fresh launch doesn't immediately count as
    // idle for the past 49 days.
    qint64 m_lastTalqInputMs = 0;
    // #46: the button Qt holds came from a finger or the pen (a mouse event Qt or Windows made from a
    // touch or pen contact). Windows' button state may then not show the contact at all (not measured on a
    // touchscreen), so it must not clear that hold; set on the press, cleared when Qt has no button left.
    bool m_buttonHeldBySynthesizedPress = false;
    // 0.53.2 — ms-since-epoch of the last moment a CALL was active (refreshed every
    // ~1 s during a call via durationChanged, and on every call-state change). The
    // install gates (the auto-install countdown, and maybeLaunchPendingInstaller for
    // an install the user accepted) defer until kPostCallInstallGraceMs
    // of NO call has elapsed, so an update that landed mid-session NEVER restarts TalQ
    // the instant a call ends — back-to-back test calls keep refreshing this and hold
    // the install off. Replaces the old immediate stateChanged→install fire that
    // restarted out from under an active session (Kalin, live 0.53.x testing).
    qint64 m_lastCallActiveMs = 0;
    static constexpr qint64 kPostCallInstallGraceMs = 180000;  // 3 min of no call
    // The header's "Join call" right after our own call ends (syncHeaderCallOffer).
    // m_ownCallToken / m_ownCallJoined: the room of the call this app is in, and
    // whether it got as far as joining. m_endedCallToken: a room whose "call in
    // progress" is not believed yet; m_endedCallListsToSkip: -1 until our leave
    // is acknowledged, then how many list refreshes still predate it.
    QString m_ownCallToken;
    bool m_ownCallJoined = false;
    QString m_endedCallToken;
    int m_endedCallListsToSkip = -1;
    quint32 m_endedCallGen = 0;                       // voids an older hold's timer
    static constexpr int kEndedCallHoldMs = 10000;    // without a leave ack
    // 0.40.16 — fire the system-tray "1 min to install" notification
    // exactly once per auto-install cycle. Cleared whenever the cycle
    // resets (cancelled, install fired, gate-blocked, etc).
    bool   m_countdownNotified = false;
    QString m_lastInstallGateNote;        // closedGateNames() at the last tick that logged
    qint64  m_lastInstallGateChangeMs = 0; // when that set last changed
    qint64  m_installHeldSinceMs = 0;      // when the install first became held (not reset by a gate swap)
    qint64  m_lastInstallGateLogMs = 0;    // last line written for it (heartbeat while it stays closed)
    QHash<QString, qint64> m_installHoldSince;   // hold item -> when it began holding (talq::trackHoldItems)
    QSet<QString> m_installHoldReleased;          // items a ceiling let go (talq::checkHoldCeiling)

    // Search bar
    class QWidget *m_searchBar = nullptr;
    class QLineEdit *m_searchInput = nullptr;
    class QListWidget *m_searchResults = nullptr;
    class QTimer *m_searchDebounce = nullptr;
    // Watches MessageListModel::historyUntilSettled for the current search-hit
    // jump (loadHistoryUntil chases a single model-level target id, so only
    // one jump can ever be in flight). A value member, not a heap allocation:
    // arming a new jump disconnects whatever the previous one left behind
    // first, so a same-room second click can never strand a connection.
    // Watcher for an in-flight loadHistoryUntil chase. ONE member, because
    // the model has ONE m_historyUntilTargetId -- see jumpToMessage().
    QMetaObject::Connection m_jumpConn;

    // State
    bool m_chatMode = false;
    bool m_darkMode = true;
    PainterTheme::Theme m_themeId = PainterTheme::Theme::Vivid;
    qreal m_fontScale = 1.0;
    bool m_showTopics = false;
    bool m_sidebarSqueezed = false;
    class QVariantAnimation *m_glide = nullptr;   // running while the lists change their widths
    std::function<void()> m_glideEnd;
    bool m_glideColumn = false;            // where it goes
    int m_glideTotal = 0;                  // the width it was worked out for
    std::optional<bool> m_listByHand;      // the list made narrow (true) or whole since this chat was opened
    bool m_topicViewPending = false;       // applyTopicView() is queued
    QPushButton *m_railBtn = nullptr;      // in the whole chat list: minify it, or keep it open
    QPushButton *m_railSearchBtn = nullptr;   // in the list as icons, where the search field starts
    QWidget *m_identityCol = nullptr;      // name and status beside the avatar
    QAction *m_railAct = nullptr;
    CloseBehavior::Mode m_closeBehavior = CloseBehavior::Mode::MinimizeToTaskbar;  // what X does
    bool m_linkPreviews = true;     // Settings > Link previews
    // Windows: RegisterWindowMessage id for the "TaskbarButtonCreated"
    // broadcast Windows sends whenever our taskbar button is created (first
    // show, restore-from-tray, Explorer restart). nativeEvent() watches for it
    // and re-applies the unread overlay badge, which SetOverlayIcon otherwise
    // loses each time the button is destroyed. 0 until registered / non-Windows.
    unsigned int m_taskbarButtonCreatedMsg = 0;
    bool m_wasMaximized = false;
    // The first chat show of this run goes to the taskbar instead of the
    // screen: "Start minimized to tray", or a restart by the auto-updater of a
    // TalQ that was minimized. Consumed by restoreChatGeometry().
    bool m_startMinimizedPending = false;
    bool m_wasFullScreen = false;  // remembered separately because isMaximized() is false in fullscreen
    bool m_geometrySaveEnabled = false;
    QString m_activeConvToken;
    // 0.65.3 — unsent composer text, keyed by conversation token, so switching
    // rooms no longer carries a half-typed message into the wrong one.
    // In-memory by design: see the note at the save/restore site.
    QHash<QString, QString> m_composerDrafts;
    QHash<QString, QHash<QString, QString>> m_parkedDrafts;   // of the accounts not on screen, by their slot
    QString m_openAfterChange;
    class BackgroundAccounts *m_otherAccounts = nullptr;
    struct OtherRing { QString slot, token; };
    std::optional<OtherRing> m_otherRing;        // the ring card is a call to an account that is not on screen
    std::optional<bool> m_answerAfterChange;     // with video: join the call of m_openAfterChange there
    void endOtherRing();
    void joinWhenConnected(const QString &token, bool withVideo);
    void ringFromOther(const QString &slot, const QString &account, const QString &token, const QString &name,
                       bool group, bool video);
    // Talk 24 voice rooms: tokens we have already auto-joined this session.
    // onConversationSelected() re-runs on every sidebar refresh and reselect,
    // so without this latch hanging up would be impossible — the next poll
    // would rejoin the call immediately. Session-scoped on purpose: after a
    // restart, opening the voice room should put you back in the call.
    QSet<QString> m_autoJoinedVoiceRooms;
    int m_activeThreadId = 0;
    QString m_activeThreadTitle;
    // #182: set by a click in the chat list that opens ANOTHER room; the first scan of that room's
    // topics decides once whether it moves to a topic (maybeOpenUnreadTopic). Cleared by anything
    // the user does that picks a place (a tab, a jump, a new topic, Home). Never set by a
    // notification, search, followed topics or any other programmatic open.
    QString m_topicPullToken;
    qint64 m_topicPullArmedMs = 0;
    int m_activeThreadColor = 0;
    bool m_isInTopicMode = false;
    int m_replyToId = 0;
    QString m_replyToAuthor;
    QString m_replyToText;
    // The reply bar's author and body for every message a scheduled reply was sent to, keyed by
    // that message's id: a refused schedule arms the reply again (scheduleFailed), and the refusal
    // can come back after the bar was cleared. Same message, same quote, so an entry is simply
    // replaced; dropped on logout with the drafts.
    struct ReplyQuote { QString author; QString bodyHtml; };
    QHash<int, ReplyQuote> m_scheduledReplyQuotes;
    int m_editingMessageId = 0;
    // Task-box ticks whose edit has not come back yet: message id -> when it was
    // sent (ms). One per message: a second tick would be worked out from the text
    // before the first one and undo it. Cleared by MessageListModel::editFinished;
    // an entry older than kTaskTickStaleMs is not believed.
    QHash<int, qint64> m_taskTickInFlight;

    QSettings m_settings;
    QTimer m_saveGeometryTimer;
    // 0.52.7 — coalesces per-topic-unread refreshes: live message batches + window
    // activation can fire rapidly, and ThreadListModel::refresh() is an un-coalesced
    // full-room fetch. A single trailing 400 ms refresh avoids overlapping fetches /
    // model-reset churn and a redundant fetch on every message you send.
    QTimer m_topicUnreadDebounce;
    CallWindow *m_callWindow = nullptr;
    IncomingCallCard *m_ringCard = nullptr;   // parentless, as the call window
    void followRing();                        // the card is up while a call rings
    void fetchRingPicture(const QString &token);
    SettingsDialog *m_settingsDialog = nullptr;
    QPointer<ImageViewerDialog> m_imageViewer;
    // Shared by the chat's "Copy image" and the viewer's Copy (see ImageClipboard.h).
    ImageClipboard *m_imageClipboard = nullptr;
    // Inline audio playback. The player is single-slot by design (see
    // AudioPlayer.h); m_audioCache maps a fileId to the copy already fetched
    // into the cache dir, so replaying a voice message costs no network.
    AudioPlayer *m_audio = nullptr;
    // A video plays in its own message (m_videoCard, a view laid over the card) or, from its
    // corner button and for a video without a card, in m_videoWindow. One player for both.
    VideoPlayer *m_video = nullptr;
    VideoSurface *m_videoCard = nullptr;
    QPointer<VideoWindow> m_videoWindow;
    int m_videoMessage = 0;
    int m_videoPending = 0;      // its message while its place on the server is looked up
    void endVideo();
    bool m_callWasActive = false;
    void setupVideo();
    void playVideo(int fileId, const QString &fileName, int messageId);
    void placeVideo();
    void showVideoWindow(bool fullScreen);
    VoiceRecorder *m_recorder = nullptr;
    // Where the recording in progress goes: the room and topic open when it was STARTED
    // (VoiceRoomPolicy.h), with the names its toast needs once that room may be gone.
    talq::voice::Place m_voiceStart;
    QString m_voiceRoomName, m_voiceTopicTitle;
    // What the user will see once a stop in progress is done (the room they are going to when a
    // navigation ended it); read by the finished handler. Set only for the length of endVoiceRecording.
    talq::voice::Place m_voiceOpenAtStop;
    bool m_voiceStopping = false;
    // Stop the recording (if any) and let VoiceRoomPolicy route it; `openAfter` is what will be on
    // screen. A failure is reported from the event loop, never inside the navigation that ended it.
    void endVoiceRecording(const talq::voice::Place &openAfter);
    // The start room is gone (left, deleted, no longer listed): discard the recording, say so.
    void discardVoiceRecordingRoomGone();
    void sayVoiceRoute(talq::voice::Route route);
    QHash<int, QString> m_audioCache;
    QSet<int> m_audioFetching;
    // The subset of m_audioFetching started by a voice card's waveform (quiet,
    // capped): a play click joins it instead of being dropped, and falls back
    // to the ordinary download if it fails.
    QSet<int> m_audioQuietFetching;
    // Who waits for a fetch in flight: called with the local path, or with an
    // empty string when the fetch ended without the file.
    QHash<int, QVector<std::function<void(const QString &)>>> m_audioWaiters;
    void playAudioAttachment(int fileId, const QString &fileName,
                             double fraction, bool onTrack);
    // Where an attachment's local copy lives in the audio cache (one name per
    // file id), shared by playback and the waveform fetch.
    static QString audioCachePath(int fileId, const QString &fileName);
    // The waveform's fetcher (VoiceWaveform::Fetcher): the clip into the SAME
    // cache playback uses, quietly (no error box) and at most `maxBytes`.
    void fetchAudioQuietly(int fileId, const QString &fileName, qint64 maxBytes,
                           std::function<void(const QString &)> done);
    void finishAudioFetch(int fileId, const QString &path);
};
