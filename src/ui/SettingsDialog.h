#pragma once

#include <QDialog>
#include <QTabWidget>
#include <QComboBox>
#include <QCheckBox>
#include <QRadioButton>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QSettings>

#include "ui/CloseBehavior.h"

class QLineEdit;
class QListWidget;
class QSlider;
class QTimer;

class MediaDeviceManager;
class NotificationManager;
class AppSettings;
class AuthManager;

class SettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit SettingsDialog(
        MediaDeviceManager *deviceManager,
        NotificationManager *notifications,
        AppSettings *appSettings,
        AuthManager *auth,
        QWidget *parent = nullptr
    );

    // Reload device combos and notification state from managers
    void refresh();
    // 0.40.15 — opens directly on the Audio & Video tab. Used by the
    // in-call BACKGROUND dropdown's "Open background settings…" entry.
    void selectAudioVideoTab();
    // By label, not index: the tab order has changed before and a
    // hardcoded index fails silently by opening the wrong page.
    void selectPhoneTab();
    // 0.52.14 — MainWindow drives the manual "Update now" button's status text
    // (e.g. "Update found — installing…", "You're up to date"); auto-reverts.
    void setUpdateNowStatus(const QString &text);
    // 0.52.17 — MainWindow pushes call-active state (from CallManager) so the live
    // background preview never opens the camera during a call (the publisher holds
    // the exclusive device — opening a 2nd consumer wedges the in-call video).
    void setCallActive(bool active);
    // 0.60.2 (2026-07-13 field RCA) — MainWindow injects CallManager's
    // long-lived BackgroundEngine so the Settings live preview reuses it
    // instead of lazily constructing a SECOND one. Two engines meant two
    // ONNX sessions (the field log showed both "ONNX Runtime session ready"
    // lines 1 ms apart from a single mode-combo click: the immediate
    // backgroundSettingsChanged emit kicked CallManager's engine, then the
    // same slot's syncBgPreview() constructed + kicked the preview's) plus a
    // duplicate GL stack — ~10-20 MB carried for the session. NOT owned.
    void setSharedBackgroundEngine(class BackgroundEngine *engine);

    // Screen-pop for inbound phone calls. Owned by MainWindow; the dialog only
    // drives pairing and reads status, so an install that never pairs shows an
    // inert tab rather than a broken one.
    void setCtiService(class CtiService *cti);

    // The ways in to the server (#185; core/EntryController.h). Owned by main(); the
    // dialog only reads it: the Account tab's "Connected through <host>" line, shown
    // only while the app reaches the server through one of the organisation's doors,
    // and the lines "Collect diagnostics" writes. Null, or an account without doors:
    // nothing new shows.
    void setEntryController(class EntryController *entries);

    // The "Keep my folders in sync" row on the General tab (spec D24). The dialog
    // holds NO state for it: it reads no setting, has no pointer to the sync
    // controller, and only REPORTS the switch (folderSyncToggled). MainWindow
    // pushes what to show, on every open and on every state change.
    struct FolderSyncUi {
        bool enabled = false;      // what the switch SHOWS (checked)
        bool available = false;    // false: the folder store is detached, read-only or failed
                                   // to load; the row is disabled and `whyNot` is shown
        bool canSyncNow = false;   // a cycle may be started now (none is running)
        QString whyNot;            // shown in place of `statusText` while !available
        QString statusText;        // the status line, already worded and translated; empty = none
    };
    // Safe to call at any time and as often as needed. It never emits
    // folderSyncToggled: the checkbox is set under a QSignalBlocker (spec D35), so
    // a programmatic revert cannot re-enter the disable path.
    void setFolderSyncUi(const FolderSyncUi &ui);

    // The "Keep my settings in sync" row under it (settings sync, #67; spec
    // docs/superpowers/specs/2026-12-07-settings-sync-design.md). The same contract: no state here,
    // MainWindow pushes what to show, and the switch is only REPORTED (settingsSyncToggled).
    struct SettingsSyncUi {
        bool enabled = false;      // what the switch SHOWS (checked)
        bool available = false;    // false: nobody signed in; the switch is disabled
        bool canSyncNow = false;   // "Sync now" is offered (shown only while enabled)
        QString statusText;        // the line under the row, already worded and translated
    };
    // Never emits settingsSyncToggled (QSignalBlocker inside).
    void setSettingsSyncUi(const SettingsSyncUi &ui);
    // Re-reads the controls of the synced settings with signals blocked: settings sync applied a
    // value from another device while this dialog may be open.
    void reloadSyncedSettings();

    // "Send debug log" (#193) beside the log controls on the General tab. No state here either:
    // MainWindow pushes what to show from DebugLogSender, and a click is only REPORTED
    // (sendDebugLogRequested). Hidden unless `visible`.
    struct DebugLogUi {
        bool visible = false;      // an organisation account whose brand file names receivers
        bool busy = false;         // a send runs: the button is disabled
        QString status;            // "", "Sending…", "Sent." or "Couldn't send: <reason>"
    };
    void setDebugLogUi(const DebugLogUi &ui);

protected:
    // Tear down the live BG preview pipeline (releases the camera so a
    // subsequent call can claim it). Sync also runs on showEvent so the
    // preview restarts naturally if the dialog re-opens.
    void hideEvent(QHideEvent *event) override;
    void showEvent(QShowEvent *event) override;
    // Fires the deferred mic-test / preview device opens from the FIRST content
    // paint, so the blocking wasapi2src/mfvideosrc init never starves the paint
    // (doing it in showEvent left the dialog blank-white until the device opened).
    void paintEvent(QPaintEvent *event) override;
    bool m_deferredDeviceStart = false;
    // Opens the mic-test / preview devices exactly once, after the dialog is on
    // screen. Called from paintEvent (primary) and a showEvent fallback timer.
    void startDeferredDevices();
    // Swallows wheel events on the BG mode combo (avoids the
    // wheel-while-hovering trap that desynced the visible mode from
    // the saved one).
    bool eventFilter(QObject *obj, QEvent *event) override;

public:
    // Shows the interface size Ctrl+= / Ctrl+- just set, without announcing it.
    void showInterfaceScale(double scale);

signals:
    void closeBehaviorChanged(CloseBehavior::Mode mode);
    void linkPreviewsChanged(bool enabled);
    // Both already stored (core/TopicView.h).
    void topicViewChanged();
    void chatListIconsOnlyChanged(bool on);
    void themeIdChanged(int themeId);   // PainterTheme::Theme as int
    // Interface size picked (a step of talq::zoom::kSteps); already stored.
    void interfaceScaleChanged(double scale);
    // The chat background was picked (a ChatPattern id); already saved under
    // ChatPattern::settingsKey(). Emitted only on a user pick.
    void chatPatternChanged(const QString &id);
    void logoutRequested();
    void checkForUpdatesRequested();
    void updateNowRequested();   // 0.52.14 — manual "Update now": check + install immediately
    // The user flipped the folder-sync switch (never emitted by setFolderSyncUi).
    void folderSyncToggled(bool on);
    // The user pressed "Sync now" under the folder-sync row.
    void folderSyncNowRequested();
    // The user flipped the settings-sync switch (never emitted by setSettingsSyncUi).
    void settingsSyncToggled(bool on);
    // The user pressed "Sync now" under the settings-sync row.
    void settingsSyncNowRequested();
    // The user pressed "Send debug log" (the button is disabled until the next setDebugLogUi).
    void sendDebugLogRequested();
    // The incoming-call ringtone was picked (already saved under Calls/incomingRingtone).
    void incomingRingtoneChanged(const QString &id);
    // #20 — fires when any Talk/Backgrounds/* QSetting is changed via
    // the Backgrounds section. CallManager listens to live-apply during
    // calls instead of waiting for the next call's pipeline rebuild.
    void backgroundSettingsChanged();
    // The call background was picked here (already stored under Talk/Backgrounds/*): the mode
    // combo, a picture in the grid, "Choose your own…", or "Remove from grid" on the picture in use.
    // Settings sync's nudge for call_background (#225); the blur strength is not synced and does
    // not emit it, and reloadSyncedSettings never does.
    void callBackgroundPicked();

private:
    // Reads the current Talk/Backgrounds/* settings and either starts /
    // reconfigures the live BG preview (Blur or Image mode) or stops it
    // (Off mode). Called from the mode combo, the strength slider, the
    // image grid, and the dialog show/hide events.
    void syncBgPreview();
    // reloadSyncedSettings' part for the Background tab: the mode combo, the grid's selection, the
    // path line and the picker's visibility, all with signals blocked. A camera preview already
    // running follows the new value; one that is not running is never started from here (a synced
    // value is no reason to open the camera).
    void reloadBackgroundControls();

    QWidget *buildAudioVideoTab();
    QWidget *buildBackgroundTab();
    QWidget *buildNotificationsTab();
    QWidget *buildGeneralTab();
    QWidget *buildAccountTab();
    QWidget *buildUpdatesTab();
    QWidget *buildPhoneTab();
    // Recomputes the Phone tab's status line from LIVE state. buildPhoneTab()
    // runs in the constructor, before setCtiService() hands over the service,
    // so anything it decided about connectedness was answered with a null
    // pointer -- "Paired and connected." was literally unreachable. This is
    // called once the service exists and on every status change after that.
    void refreshCtiStatusLabel();
    void populateDeviceCombos();
    void populateCameraQualityCombo();  // fills from selected camera's caps
    // Shows or hides the Account tab's "Connected through <host>" line (#185).
    void refreshConnectedThrough();
    // Rebuilds the Account tab's offers of the ways in the organisation added and the
    // user has not accepted yet, one line with a Use button each (#185).
    void refreshEntryOffers();
    void loadNotificationSettings();
    void loadGeneralSettings();

    // Backend (not owned)
    MediaDeviceManager *m_deviceManager;
    NotificationManager *m_notifications;
    AppSettings *m_appSettings;
    AuthManager *m_auth;

    QSettings m_settings;
    QTabWidget *m_tabs = nullptr;

    // Audio & Video tab
    QComboBox *m_micCombo = nullptr;
    // Live "is my mic working?" test under the Microphone picker: a capture
    // pipeline on the SELECTED device feeding a level meter. Started on dialog
    // open / device change, stopped on close.
    class MicTester   *m_micTester = nullptr;
    class MicLevelBar *m_micLevel  = nullptr;
    QComboBox *m_speakerCombo = nullptr;
    QComboBox *m_cameraCombo = nullptr;
    QComboBox *m_cameraQualityCombo = nullptr;
    QCheckBox *m_keepFullFpsCheck = nullptr;   // "Keep full frame rate in dim light"
    QCheckBox *m_noiseSuppression = nullptr;
    QCheckBox *m_autoGainControl = nullptr;
    QCheckBox *m_echoCancellation = nullptr;
    QCheckBox *m_ssBorderCheck = nullptr;   // #72 — monitor-share border toggle

    // #20 Background section — Off / Blur / Image picker, blur strength
    // slider, 8-bundled-thumbnail grid + Choose… for user-supplied
    // images. Settings keys mirror upstream Talk:
    // Talk/Backgrounds/virtualBackground*.
    QComboBox   *m_bgModeCombo          = nullptr;
    QSlider     *m_bgBlurStrengthSlider = nullptr;
    QLabel      *m_bgImagePathLabel     = nullptr;
    QListWidget *m_bgImageGrid          = nullptr;
    // Container for the "Background image" section (header + grid +
    // browse row). Shown only when mode == Image; hidden in Off/Blur.
    QWidget     *m_bgImageSection       = nullptr;
    // Live camera preview that runs the user's selected BG mode end-to-
    // end without joining a call. The preview SOURCE is lazy-created the
    // first time the user picks Blur/Image and torn down on dialog close.
    // 0.60.2: the ENGINE is CallManager's, injected via
    // setSharedBackgroundEngine() — the dialog used to own a second one
    // ("so it doesn't fight a call-active engine for the GL context", but
    // sharing is safe: BackgroundEngine::processFrame serialises all
    // callers on its worker thread, and the preview never runs during a
    // call anyway — see m_callActive). QPointer because the engine's owner
    // (CallManager) may be destroyed before this dialog at app teardown.
    QLabel                  *m_bgPreviewLabel   = nullptr;
    class BgPreviewSource   *m_bgPreviewSource  = nullptr;
    QPointer<class BackgroundEngine> m_bgPreviewEngine;   // shared, NOT owned
    // True while a call is active (pushed by MainWindow from CallManager state).
    // The publisher holds the exclusive (Windows MF) camera during a call, so
    // syncBgPreview() must NOT open the device for the preview while this is set
    // — doing so steals the camera and wedges the in-call video (a field tester, 0.52.16).
    bool                     m_callActive       = false;
    // Debouncer: dragging the slider used to fire 20 QSettings writes +
    // 20 backgroundSettingsChanged emits in a fraction of a second; the
    // signal handler on the CallManager side reconfigured the publisher
    // pipeline each time. The timer collapses a continuous drag to one
    // write + emit (~200 ms after the last drag tick).
    QTimer    *m_bgSettingsDebounce   = nullptr;

    // Notifications tab
    QCheckBox *m_notifEnabled = nullptr;
    QCheckBox *m_countMuted = nullptr;
    QRadioButton *m_stylePopup = nullptr;
    QRadioButton *m_styleWindows = nullptr;
    QComboBox *m_soundCombo = nullptr;   // the Direct sound: None / System default / bundled tones
    QComboBox *m_groupSoundCombo = nullptr; // the Group sound: Same as direct messages / the same list
    QComboBox *m_ringtoneCombo = nullptr; // incoming-call ringtone
    QComboBox *m_outgoingRingtoneCombo = nullptr; // outgoing-call (calling…) tone

    // General tab
    QCheckBox *m_autoStart = nullptr;
    QCheckBox *m_startMinimized = nullptr;
    QComboBox *m_closeBehaviorCombo = nullptr;
    QCheckBox *m_linkPreviews = nullptr;
    // Folder sync row; filled only by setFolderSyncUi().
    QCheckBox *m_folderSync = nullptr;
    QLabel *m_folderSyncStatus = nullptr;
    QPushButton *m_folderSyncNow = nullptr;
    // Settings sync row; filled only by setSettingsSyncUi().
    QCheckBox *m_settingsSync = nullptr;
    QLabel *m_settingsSyncStatus = nullptr;
    QPushButton *m_settingsSyncNow = nullptr;
    QCheckBox *m_detailedLogging = nullptr;
    // "Send debug log"; filled only by setDebugLogUi().
    QWidget *m_debugLogRow = nullptr;
    QPushButton *m_debugLogSend = nullptr;
    QLabel *m_debugLogStatus = nullptr;
    QComboBox *m_themeCombo = nullptr;
    QComboBox *m_interfaceScaleCombo = nullptr;
    QComboBox *m_chatPatternCombo = nullptr;
    QComboBox *m_chatListCombo = nullptr;    // whole, or icons and counters
    QComboBox *m_topicViewCombo = nullptr;   // bar or column

    // Updates tab
    class CtiService *m_cti = nullptr;
    QCheckBox  *m_ctiEnabled   = nullptr;
    QLineEdit  *m_ctiServerUrl = nullptr;
    QLineEdit  *m_ctiErpUrl    = nullptr;
    QPushButton *m_ctiPairBtn  = nullptr;
    QPushButton *m_ctiUnpairBtn = nullptr;
    QLabel     *m_ctiStatus    = nullptr;

    QCheckBox *m_updatesAutoCheck = nullptr;
    QCheckBox *m_updatesBeta = nullptr;
    // 0.40.2 —auto-install on idle. The checkbox gates the whole feature;
    // the combo picks how long the user must have been idle before the
    // background self-restart fires.
    QCheckBox *m_updatesAutoInstall = nullptr;
    QComboBox *m_updatesIdleWait = nullptr;
    QPushButton *m_updateNowBtn = nullptr;   // 0.52.14 — manual "Update now" (doubles as status)

    // Account tab
    QLabel *m_displayNameLabel = nullptr;
    QLabel *m_serverUrlLabel = nullptr;
    QLabel *m_connectedThroughLabel = nullptr;   // #185: only while on a door
    QWidget *m_entryOffers = nullptr;            // #185: the offers of a way in (refreshEntryOffers)
    QPointer<class EntryController> m_entries;   // not owned
    QLabel *m_ncVersionLabel = nullptr;
    QLabel *m_talkVersionLabel = nullptr;
    QLabel *m_talqVersionLabel = nullptr;
};
