#pragma once

#include <QObject>
#include <QSystemTrayIcon>
#include <QMenu>
#include <QByteArray>
#include <QHash>
#include <QMap>
#include <QPixmap>
#include <QStringList>
#include <QVector>

class QWidget;

#ifdef Q_OS_WIN
struct ITaskbarList3;
#endif

/**
 * Manages system tray icon, desktop notifications, and notification sounds.
 *
 * Sound id values (persisted as QSettings key Notifications/soundId):
 * - "none"     — silent
 * - "system"   — Windows system notification sound (PlaySoundW SND_ALIAS)
 * - "<tone>"   — one of the bundled tones from bundledTones() (default
 *               "chime"); bytes loaded from :/sounds/<tone>.wav
 * The first start stores "chime" without anyone picking it; setSoundId (every
 * pick, and settings sync's apply) also stores Notifications/soundPicked = true,
 * which is how settings sync tells a picked chime from that default. The first
 * pick of the sound already in effect emits soundIdChanged too: the marker
 * turns an unset sound into chime, a change settings sync must hear of.
 *
 * Chat sounds (#187, core/ChatSoundLogic.h): that sound is the DIRECT sound
 * ("Direct messages and mentions"). Notifications/groupSoundId is the Group
 * sound: absent or "same" = follow the Direct sound, so nothing changes until
 * someone picks one. A chat's own sound lives in ChatSounds/<scopeKey> (one
 * JSON value per account, local to this PC, never synced).
 */
class NotificationManager : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString soundId READ soundId WRITE setSoundId NOTIFY soundIdChanged)
    Q_PROPERTY(bool notificationsEnabled READ isNotificationsEnabled WRITE setNotificationsEnabled NOTIFY notificationsEnabledChanged)

public:
    explicit NotificationManager(QObject *parent = nullptr);
    ~NotificationManager() override;

    void setWindow(QWidget *window);

    QString soundId() const { return m_soundId; }
    void setSoundId(const QString &id);
    // Single source of truth for the bundled tone roster. Order here is the
    // order shown in the Settings combo and the tray sound submenu.
    // Each pair: { id, displayLabel }.
    static QVector<QPair<QString, QString>> bundledTones();
    // Play the currently-selected sound once (for the Settings audition).
    void playCurrentSound();
    // Play a bundled tone once (the auditions of the Group combo and the chat's
    // "Chat sound" menu). Quiet for none, system, "same" and an id this build lacks.
    void playSound(const QString &id);
    // Every sound id this build can play: none, system and the bundled tones.
    static QStringList knownSoundIds();
    // The name shown for a sound id ("None", "System default", a tone's label).
    static QString soundLabel(const QString &id);

    // The Group sound as stored: empty (never picked), "same", or a sound id
    // (one this build may not have; it is then read as "same" and left alone).
    QString groupSoundId() const { return m_groupSoundId; }
    // Its only writer (the Settings combo). Never syncs: no soundIdChanged.
    void setGroupSoundId(const QString &id);

    // A chat's own sound, per account. Attached with the account's scope key
    // (next to settings sync's attach); detaching forgets the map in memory only.
    void attachChatSounds(const QString &scopeKey);
    void detachChatSounds();
    // Empty = the chat has none (also while the stored value is read-only).
    QString chatSound(const QString &token) const;
    // An empty id is "Default": the entry goes. Written at once, nowhere else.
    void setChatSound(const QString &token, const QString &soundId);
    // Written by a newer TalQ on this PC: no chat sound plays, the menu is disabled.
    bool chatSoundsReadOnly() const { return m_chatSoundsReadOnly; }
    // No account attached (no scope key yet): a pick would have nowhere to go.
    bool chatSoundsAttached() const { return !m_chatSoundsScope.isEmpty(); }
    // The sound a chat message (or a popup's batch of them) plays; `direct` is its
    // kind (ChatSoundLogic.h). Passed to notify().
    QString soundForChat(const QString &token, int chatType, bool direct) const;
    // What a chat plays without a sound of its own (the menu's "Default (%1)").
    QString defaultSoundForChat(int chatType) const;
    bool isNotificationsEnabled() const { return m_notificationsEnabled; }
    void setNotificationsEnabled(bool v);
    // "Count unread messages from muted chats" (Settings > Notifications). Off by
    // default: a chat set to Never adds nothing to the unread numbers (its badge,
    // a folder's total, the tray and taskbar count). Persisted; the setter is its
    // only writer. The numbers themselves are the conversation model's job.
    bool countMutedChats() const { return m_countMutedChats; }
    void setCountMutedChats(bool v);
    // Own status is Do Not Disturb: notify() and notifySilently() raise NOTHING
    // -- no popup, no sound. Only notifyFeedback() still shows (still silent).
    void setDoNotDisturb(bool on) { m_doNotDisturb = on; }
    bool isDoNotDisturb() const { return m_doNotDisturb; }

    // Something arrived from OUTSIDE (a message, a second caller, a server
    // notice). Silent in Do Not Disturb: no popup and no sound. This is the
    // default on purpose -- a new caller is quiet in DND unless it opts out.
    // `soundId`: the sound to play (soundForChat); empty = the Direct sound, as for
    // every notice that is not a chat message.
    Q_INVOKABLE void notify(const QString &title, const QString &message, bool alwaysSound = false,
                            const QString &token = QString(), const QString &soundId = QString());
    // Feedback about something the user is doing RIGHT NOW (their own outgoing
    // call, a screen share they started, a reminder they just set). Do Not
    // Disturb must not swallow it -- a share that silently failed is worse than
    // a toast -- but it never makes a sound in DND. Use sparingly: anything
    // that came from another person or from the server belongs in notify().
    // Something from an account that is not on screen. It has its own Do Not Disturb, which the caller has asked;
    // the one of the account on screen says nothing about it.
    void notifyOtherAccount(const QString &title, const QString &message, const QString &token, const QString &soundId = QString());
    void notifyFeedback(const QString &title, const QString &message, bool alwaysSound = false, const QString &token = QString());
    Q_INVOKABLE void clearNotifications();
    Q_INVOKABLE void updateUnreadCount(int count);

    // Light or clear the tray's connection-fault disc. Stays lit until the
    // fault clears -- it is the surface the user cannot dismiss.
    void setConnectionAlarm(bool on, const QString &reason = QString());

    // Raise a connection-fault popup. Never plays a sound and is not
    // suppressed when the window has focus; returns whether it was actually
    // shown. See the implementation for why notify() is wrong for this.
    bool notifyConnectionFault(const QString &title, const QString &message);
    // A popup that never makes a sound, shown whether or not TalQ is focused;
    // respects notificationsEnabled and Do Not Disturb. For app notices that are
    // not messages. Returns whether it went out.
    bool notifySilently(const QString &title, const QString &message);
    // Re-assert the Windows taskbar overlay badge for the CURRENT unread count,
    // bypassing updateUnreadCount()'s "count unchanged" early-return. MainWindow
    // calls this whenever the taskbar button is (re)created — first show,
    // restore-from-tray, Explorer restart — because ITaskbarList3::SetOverlayIcon
    // only persists while the button exists. No-op on non-Windows.
    void reapplyTaskbarOverlay();

    Q_PROPERTY(QString notifStyle READ notifStyle WRITE setNotifStyle NOTIFY notifStyleChanged)

    QString notifStyle() const { return m_notifStyle; }
    void setNotifStyle(const QString &style);

signals:
    void soundIdChanged();
    void groupSoundIdChanged();
    void notificationsEnabledChanged();
    void countMutedChatsChanged();
    void notifStyleChanged();
    void showRequested();
    void desktopPopupRequested(const QString &title, const QString &message, const QString &token);

private:
    void setupTrayIcon();
    // The single writer of the tray icon + tooltip: composites the unread
    // badge and the fault disc in one pass so neither can erase the other.
    void refreshTrayIcon();
    // Rewrites an unknown Direct sound id to chime (the bytes come from m_toneCache).
    void loadSoundForId(const QString &id);
    void loadToneCache();
    void playTone(const QString &id);   // a bundled tone from m_toneCache; nothing for any other id
    void playSystemSound();
    // The one body behind notify() and notifyFeedback(); `feedback` is the only
    // difference (whether Do Not Disturb still lets the popup through).
    void deliver(const QString &title, const QString &message, bool alwaysSound,
                 const QString &token, bool feedback, const QString &soundId);
    void onTrayActivated(QSystemTrayIcon::ActivationReason reason);

    QSystemTrayIcon *m_trayIcon = nullptr;
    QMenu *m_trayMenu = nullptr;
    QWidget *m_window = nullptr;
    QString m_soundId = "chime";       // see header doc for valid values
    QString m_notifStyle = "popup";    // "popup" (TalQ's own desktop card) or "windows" (toast)
    bool m_notificationsEnabled = true;
    bool m_countMutedChats = false;
    bool m_doNotDisturb = false;
    int m_unreadCount = 0;
    // Every bundled tone's bytes, loaded once in the constructor and never changed or freed while
    // the app runs: PlaySoundA(SND_MEMORY | SND_ASYNC) reads them WHILE it plays, so a buffer that
    // is replaced (a new pick mid-sound) would be read after it was freed.
    QHash<QString, QByteArray> m_toneCache;
    QString m_groupSoundId;               // as stored; see groupSoundId()
    QString m_chatSoundsScope;            // the attached account's scope key, empty = none
    QMap<QString, QString> m_chatSounds;  // token -> sound id (as stored)
    bool m_chatSoundsReadOnly = false;
    QPixmap m_baseIcon;
    bool m_connectionAlarm = false;
    QString m_alarmReason;

#ifdef Q_OS_WIN
    // Taskbar overlay (the small badge on the app's taskbar button).
    // Qt6 dropped QtWinExtras, so we go straight to ITaskbarList3.
    void updateTaskbarOverlay(int count);
    ITaskbarList3 *m_taskbar = nullptr;
#endif
};
