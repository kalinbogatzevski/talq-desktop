#pragma once

#include <QDialog>
#include <QElapsedTimer>
#include <QImage>
#include <QSet>
#include <QTemporaryDir>
#include <QVector>
#include <functional>
#include "core/RoomParticipant.h"
#include "core/BotInfo.h"
#include "core/NcUser.h"
#include "ui/LineList.h"

class ApiClient;
class ImageViewerDialog;
class ShiftStatusService;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QMargins;
class QPushButton;
class QScreen;
class QCheckBox;
class QScrollArea;
class QPlainTextEdit;
class QStackedWidget;
class QWidget;
class QVBoxLayout;
class QProgressBar;
namespace talq::settingsui { class Row; class NavButton; }

/**
 * Manage an existing Nextcloud Talk room: its members, its name, picture and
 * description, its files and bots, and leaving or deleting it. Built like the
 * Settings window: the sections on the left, the open one on the right.
 *
 * Emits `roomChanged` when changes were made so the caller can refresh the
 * sidebar, and `roomDeleted` when the room was removed or the current user
 * left.
 */
class ConversationInfoDialog : public QDialog
{
    Q_OBJECT
    // tests/conversation_info_dialog_test.cpp: fills the dialog through the
    // real row builders and drives the add-people handlers without a server.
    friend struct ConversationInfoDialogTestPeer;
public:
    // Optional. Absent means rows render exactly as they do today. This is
    // the only surface that can carry shift state for a GROUP room.
    void setShiftStatus(ShiftStatusService *shiftStatus);

    ConversationInfoDialog(ApiClient *api,
                           const QString &token,
                           const QString &currentName,
                           const QString &currentDescription,
                           int roomType,
                           int myParticipantType,
                           QWidget *parent = nullptr);

    // SIP dial-in, if the room has it. `sipEnabled` is the room's state
    // (0 off, 1 on, 2 on without a per-user PIN) and `pin` is THIS user's
    // dial-in code. Called by the owner, which reads both from the
    // conversation list; a room without SIP shows nothing at all.
    void setSipInfo(int sipEnabled, const QString &pin);

    // Talk 25: what kind of room this is and what the server will refuse in it.
    // Read by the owner from the conversation list, like setSipInfo(); a room of
    // an older server passes the defaults and the dialog is exactly what it was.
    struct Talk25State {
        int attributes = 0;          // bit-flags, core/ServerCapabilities.h
        bool canLeave = true;        // the server's canLeaveConversation
        bool canDelete = true;       // the server's canDeleteConversation
        QString objectType;          // "classified" = queued for auto-deletion
        qint64 classifiedDeleteAt = 0;  // earliest deletion, Unix s (0 = none queued)
        int classifiedRetentionDays = 0;
        bool canPreserve = false;    // server has `preserve-conversation`
        bool canKeep = false;        // server has `unbind-conversation`
    };
    void setTalk25State(const Talk25State &state);

signals:
    void roomChanged();   // name/description/members changed
    void roomDeleted();   // room deleted OR current user left
    // A member row was clicked. The owner opens the person card; this dialog
    // deliberately does not own it, so every avatar surface shows the same
    // card wired the same way.
    void personCardRequested(const QString &actorId, const QString &displayName,
                             const QRect &anchorGlobal);

protected:
    void changeEvent(QEvent *e) override;   // re-theme on palette change
    void keyPressEvent(QKeyEvent *e) override;
    void resizeEvent(QResizeEvent *e) override;
    void done(int result) override;
    // Picks the dialog's size for the screen it opens on, once, before QDialog centres it.
    void showEvent(QShowEvent *e) override;
    // The picture's click, and Esc, Tab and Down in the fields.
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void onFindChanged();
    void onLeaveClicked();
    void onDeleteClicked();
    void onClearHistoryClicked();
    void onChangeAvatar();   // #25 — pick + upload a group picture
    void onPreserveToggled(bool checked);
    void onKeepClicked();

private:
    enum Page { Members, About, Files, Bots, Leave, PageCount };
    void buildWindow();
    // A section: its title and a line about it, then what the caller adds. `scrolls` for a section of
    // rows; a section with a list of its own fills the height with it.
    QVBoxLayout *addPage(Page page, const QString &glyph, const QString &title, const QString &about,
                         bool scrolls);
    void openPage(Page page);
    void layoutNav();           // names, or icons in a narrow window
    void showIdentity();        // the chat's name on the left, elided
    // The status line, with "Undo" beside what can be taken back.
    void say(const QString &text, bool error = false, const std::function<void()> &undo = nullptr);
    void fail(const QString &what, const QString &why, const std::function<void()> &again = nullptr);
    // `then` hears whether the server has it now (true also when there was nothing to save).
    void saveName(const std::function<void(bool)> &then = nullptr);
    void saveDescription(const std::function<void(bool)> &then = nullptr);
    void sendPicture(const QString &path);
    void viewPicture(const QString &title, const QString &path);
    void removePicture();
    std::function<void()> putBack(const QImage &before);
    void pictureBusy(bool on);
    void takeOut(const QString &id, const QString &source, const QString &name, bool again);
    void enterInFind();
    bool rowShown(const QString &id, const QString &source) const;
    QString leaveMeans() const;
    bool confirm(const QString &title, const QString &text, const QString &verb);
    void applyChrome();         // palette-driven
    // Screen fit. The size is chosen ONCE, at the first show, no taller than the work area of the screen
    // the dialog opens on (its parent window's, which is where QDialog centres it) minus the window frame.
    // Whatever arrives later scrolls inside it. The one exception is shrinkToScreen().
    QScreen *screenToFit() const;
    QMargins frameMarginsForFit() const;
    void sizeForScreen();
    void keepOnScreen();
    // Moved to another screen (dragged there, or its screen went away): if the dialog is taller
    // or wider than that screen's work area, it shrinks to it. It never grows, and its position
    // stays the user's (a move during a drag would fight the mouse).
    void shrinkToScreen();
    bool m_placed = false;
    // Re-derives everything the Talk 25 state controls (the explanation, the
    // preserve switch, the keep row, Leave / Clear history / Delete). Idempotent.
    void applyTalk25State();
    void refreshParticipants();
    void populateParticipants(const QVector<RoomParticipant> &items);
    // The one list: the members, narrowed by what is typed, and under them who else could be added.
    void showPeople();
    void runAddSearch();
    // A search reply for `query`, the search with generation `seq`.
    void showAddSearchResults(int seq, const QString &query, bool ok, const QVector<NcUser> &users);
    void addPerson(const QString &id, const QString &source, const QString &name);
    // What follows an add request: `queryAtClick` is what the field held when "Add" was clicked.
    void onParticipantAdded(const QString &id, const QString &source, const QString &name,
                            const QString &queryAtClick, bool ok, const QString &err);
    void setModerator(qint64 attendeeId, const QString &name, bool on);
    void removePerson(qint64 attendeeId, const QString &name, const std::function<void()> &undo);
    void memberMenu(qint64 attendeeId, const QPoint &onScreen);
    bool canManage(const RoomParticipant &p) const;
    void fetchPicture(const QString &userId);
    void refreshBots();
    void populateBotRow(const BotInfo &bot);
    void switchBot(int botId, const QString &name, bool on);
    QWidget *botRow(const BotInfo &bot, bool on, const QString &about);
    void loadServerBots();
    static void clearRows(QVBoxLayout *rows);
    void refreshSharedFiles(int pages = 5);   // at most so many pages until something new is found
    void showFiles();
    void applyAvatarPixmap(const QImage &img);   // #25 — center-crop to the disc (no stretch)
    void fetchRoomAvatar();                       // #25 — load the CURRENT room avatar on open
    // A click on the group picture shows it large. This dialog is application-modal, and a
    // top-level window that is not its child would be blocked by that, so the viewer is a
    // child window of the dialog (and goes with it).
    void showRoomPicture();
    ImageViewerDialog *m_pictureViewer = nullptr;

    ApiClient   *m_api = nullptr;
    ShiftStatusService *m_shiftStatus = nullptr;
    QString      m_token;
    int          m_roomType = 0;
    int          m_myType   = 0;
    bool         m_amOwnerOrMod = false;

    QString      m_name;                        // as the server has them
    QString      m_description;
    bool         m_canAdd = false;
    struct Saving { QString text; bool running = false; QVector<std::function<void(bool)>> waiting; };
    Saving       m_nameSaving, m_descSaving;    // on its way to the server, and who waits for the answer
    QString      m_refusedWith;                 // what the fields held when closing could not save them
    QElapsedTimer m_closeAsked;                 // closing waits for what is on its way
    bool         m_pictureOnItsWay = false;
    bool         m_descTooLong = false;
    QLineEdit   *m_botNumber = nullptr;
    bool         m_gone = false;                // left or deleted: nothing more to save

    QWidget     *m_nav = nullptr;
    QLabel      *m_navAvatar = nullptr;
    QLabel      *m_navName = nullptr;
    QStackedWidget *m_pages = nullptr;
    talq::settingsui::NavButton *m_navButtons[PageCount] = {};

    QPushButton *m_avatar = nullptr;
    bool         m_pictureRead = false;         // the server has answered what it is
    bool         m_hadPicture = false;          // one of its own, not the server's drawing
    QTemporaryDir m_tempPictures;
    QImage       m_picture;                     // the chat's picture, for both places
    QPushButton *m_changeAvatarBtn = nullptr;
    QPushButton *m_removeAvatarBtn = nullptr;
    QProgressBar *m_avatarProgress = nullptr;   // busy bar during upload
    QLineEdit   *m_nameEdit = nullptr;          // moderators only, like the next one
    QPlainTextEdit *m_descEdit = nullptr;
    class QFrame *m_descBox = nullptr;

    QLabel      *m_memberCount = nullptr;
    QLineEdit   *m_find = nullptr;
    talq::LineList *m_people = nullptr;
    QVector<RoomParticipant> m_members;
    QString      m_membersNote;                 // shown in place of the members: loading, refused
    int          m_membersSeq = 0;
    QVector<NcUser> m_found;                    // who the search found
    QString      m_foundNote;
    std::function<void()> m_takeOut;            // an Undo waiting for the members to be read
    bool         m_foundFailed = false;
    bool         m_enterWaits = false;          // Enter came before the search's answer
    QString      m_failedWhy;
    QString      m_failedAdd;                   // the one the server would not add
    QString      m_adding;                      // the id being added now
    class QTimer *m_addDebounce = nullptr;
    int          m_addSearchSeq = 0;   // generation of the search the list may show

    talq::settingsui::Row *m_leaveRow = nullptr;
    talq::settingsui::Row *m_clearRow = nullptr;
    talq::settingsui::Row *m_deleteRow = nullptr;
    QPushButton *m_leaveBtn = nullptr;
    QPushButton *m_clearHistoryBtn = nullptr;
    QPushButton *m_deleteBtn = nullptr;
    QLabel      *m_sipLabel = nullptr;

    // Talk 25. Hidden until setTalk25State() says there is something to show.
    Talk25State  m_talk25;
    QWidget     *m_kindBox = nullptr;
    QLabel      *m_kindLabel = nullptr;       // what this kind of room is
    QCheckBox   *m_preserveCheck = nullptr;   // owner only
    talq::settingsui::Row *m_preserveRow = nullptr;
    QLabel      *m_preserveHint = nullptr;
    bool         m_keepSeen = false;
    bool         m_preserving = false;
    bool         m_botsBusy = false;
    QWidget     *m_keepRow = nullptr;         // classified: deletion notice + Keep
    QLabel      *m_keepLabel = nullptr;
    QPushButton *m_keepBtn = nullptr;         // moderators only
    QLabel      *m_status = nullptr;
    QPushButton *m_undo = nullptr;
    std::function<void()> m_undoes;

    // Everyone sees the bots; only moderators switch them.
    QWidget     *m_botsContainer = nullptr;
    QVBoxLayout *m_botsLayout = nullptr;
    QPushButton *m_addBotLink = nullptr;
    QWidget     *m_moreBots = nullptr;    // what it opens: the server's other bots, and one by its number
    QVBoxLayout *m_serverBots = nullptr;
    QSet<int>    m_botsHere;
    int          m_botsRefreshSeq = 0;   // guards async-callback races

    // What was shared, read from the chat itself a page at a time.
    talq::LineList *m_files = nullptr;
    QVector<talq::LineList::Line> m_fileLines;
    QSet<QString> m_fileIds;
    qint64       m_filesBefore = 0;             // the oldest message looked at, and when it was written
    qint64       m_filesSince = 0;
    enum class FileState { Reading, More, All, Failed } m_fileState = FileState::Reading;
    QLineEdit   *m_findFile = nullptr;
};
