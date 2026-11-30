#include "core/NotificationManager.h"
#include "core/Organisation.h"
#include "core/NotificationEnabledStore.h"
#include "core/ShutdownWatchdog.h"
#include "core/MicInUse.h"
#include <QApplication>
#include <QWidget>
#include <QIcon>
#include <QFile>
#include <QActionGroup>
#include <QPainter>
#include <QPixmap>
#include <QFont>
#include <QFontMetrics>
#include <QSettings>
#include <QVector>
#include <QDebug>

#ifdef Q_OS_WIN
#include <windows.h>
#include <mmsystem.h>
#include <shobjidl.h>
#endif

NotificationManager::NotificationManager(QObject *parent)
    : QObject(parent)
{
    // Resolve the persisted sound id, with a one-shot migration from the
    // pre-0.33 key "soundMode" ("internal"→"chime"). After this block
    // m_soundId is one of none/system/<known tone> and Notifications/soundId
    // is written.
    QSettings s("TalQ", "TalQ");
    s.beginGroup("Notifications");
    if (s.contains("soundId")) {
        m_soundId = s.value("soundId").toString();
    } else if (s.contains("soundMode")) {
        const QString old = s.value("soundMode").toString();
        if (old == "system")    m_soundId = "system";
        else if (old == "none") m_soundId = "none";
        else                    m_soundId = "chime";  // includes "internal"
        s.setValue("soundId", m_soundId);
    } else {
        m_soundId = "chime";
        s.setValue("soundId", m_soundId);
    }
    s.endGroup();

    // The persisted "Desktop notifications" switch. Assigned to the member directly, not through
    // setNotificationsEnabled (its only writer), so startup writes nothing to the key. It must be
    // read before setupTrayIcon(): the tray action takes its checked state from the member.
    m_notificationsEnabled = talq::loadNotificationsEnabled(s);
    // Muted chats are NOT counted unless the user said so. Read straight into the member
    // (startup writes nothing); the setter is the only writer of the key.
    s.beginGroup(QStringLiteral("Notifications"));
    m_countMutedChats = s.value(QStringLiteral("countMuted"), false).toBool();
    s.endGroup();

    loadSoundForId(m_soundId);

    m_baseIcon = QPixmap(":/logo.png").scaled(32, 32, Qt::KeepAspectRatio, Qt::SmoothTransformation);

    setupTrayIcon();
}

QVector<QPair<QString, QString>> NotificationManager::bundledTones()
{
    // Order = order shown in Settings combo + tray submenu. Default = first.
    return {
        { QStringLiteral("chime"),  tr("Chime")  },
        { QStringLiteral("pop"),    QStringLiteral("Pop")    },
        { QStringLiteral("ding"),   tr("Ding")   },
        { QStringLiteral("notify"), tr("Notify") },
        { QStringLiteral("soft"),   tr("Soft")   },
        { QStringLiteral("tone"),   tr("Tone")   },
    };
}

void NotificationManager::loadSoundForId(const QString &id)
{
    if (id == QLatin1String("none") || id == QLatin1String("system")) {
        m_wavData.clear();
        return;
    }
    bool known = false;
    for (const auto &t : bundledTones())
        if (t.first == id) { known = true; break; }
    if (!known) {
        qWarning() << "NotificationManager: unknown soundId" << id
                   << "— falling back to chime";
        QSettings s("TalQ", "TalQ");
        s.beginGroup("Notifications");
        s.setValue("soundId", "chime");
        s.endGroup();
        m_soundId = QStringLiteral("chime");
    }
    // m_soundId == id on the known-id path; on the unknown-id path the
    // fallback above set m_soundId = "chime". Either way m_soundId is the
    // tone to load.
    QFile f(QStringLiteral(":/sounds/%1.wav").arg(m_soundId));
    if (f.open(QIODevice::ReadOnly)) {
        m_wavData = f.readAll();
    } else {
        qWarning() << "NotificationManager: cannot open" << f.fileName();
        m_wavData.clear();
    }
}

NotificationManager::~NotificationManager()
{
    qInfo() << "[SHUTDOWN] ~NotificationManager begin";   // 0.51.15 TEMP hang diag
    delete m_trayMenu;
#ifdef Q_OS_WIN
    if (m_taskbar) {
        m_taskbar->Release();
        m_taskbar = nullptr;
    }
#endif
}

void NotificationManager::setWindow(QWidget *window)
{
    m_window = window;
}

void NotificationManager::setupTrayIcon()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable())
        return;

    m_trayIcon = new QSystemTrayIcon(this);
    m_trayIcon->setIcon(QIcon(":/logo.png"));
    m_trayIcon->setToolTip(talq::appDisplayName());

    m_trayMenu = new QMenu();

    auto *showAction = m_trayMenu->addAction("Show TalQ");
    connect(showAction, &QAction::triggered, this, [this]() {
        emit showRequested();
    });

    m_trayMenu->addSeparator();

    // Sound submenu — fed from bundledTones() so the tray list and the
    // Settings combo never drift apart.
    auto *soundMenu = m_trayMenu->addMenu("Sound");
    auto *soundGroup = new QActionGroup(soundMenu);
    auto addSoundAction = [this, soundMenu, soundGroup]
                          (const QString &id, const QString &label) {
        auto *a = soundMenu->addAction(label);
        a->setCheckable(true);
        a->setChecked(m_soundId == id);
        a->setActionGroup(soundGroup);
        connect(a, &QAction::triggered, this, [this, id]() { setSoundId(id); });
    };
    addSoundAction("none",   "None");
    addSoundAction("system", "System default");
    soundMenu->addSeparator();
    for (const auto &t : bundledTones())
        addSoundAction(t.first, t.second);

    auto *notifAction = m_trayMenu->addAction("Desktop notifications");
    notifAction->setCheckable(true);
    notifAction->setChecked(m_notificationsEnabled);
    connect(notifAction, &QAction::toggled, this, &NotificationManager::setNotificationsEnabled);

    m_trayMenu->addSeparator();

    auto *quitAction = m_trayMenu->addAction("Quit");
    connect(quitAction, &QAction::triggered, qApp, []() {
        // Arm the force-exit watchdog at the trigger so Quit ALWAYS terminates
        // the process, even if a teardown step (GStreamer / GPU driver / a
        // worker thread) wedges — a lingering talq.exe is what made Quit "do
        // nothing" + blocked auto-update (field 2026-06-18). See ShutdownWatchdog.h.
        talq::armShutdownWatchdog(6);
        qApp->quit();
    });

    m_trayIcon->setContextMenu(m_trayMenu);

    connect(m_trayIcon, &QSystemTrayIcon::activated,
            this, &NotificationManager::onTrayActivated);

    m_trayIcon->show();
}

void NotificationManager::onTrayActivated(QSystemTrayIcon::ActivationReason reason)
{
    if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
        emit showRequested();
    }
}

void NotificationManager::playInternalSound()
{
#ifdef Q_OS_WIN
    if (!m_wavData.isEmpty()) {
        // Play from memory — bypasses Windows DND/Focus Assist
        PlaySoundA(m_wavData.constData(), NULL, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    }
#endif
}

void NotificationManager::playSystemSound()
{
#ifdef Q_OS_WIN
    // Uses Windows system notification sound — respects DND/Focus Assist
    PlaySoundW(L"SystemNotification", NULL, SND_ALIAS | SND_ASYNC | SND_NODEFAULT);
#endif
}

void NotificationManager::notify(const QString &title, const QString &message, bool alwaysSound, const QString &token)
{
    deliver(title, message, alwaysSound, token, /*feedback=*/false);
}

void NotificationManager::notifyFeedback(const QString &title, const QString &message, bool alwaysSound, const QString &token)
{
    deliver(title, message, alwaysSound, token, /*feedback=*/true);
}

void NotificationManager::deliver(const QString &title, const QString &message, bool alwaysSound,
                                  const QString &token, bool feedback)
{
    // Notifications off means off: no popup AND no sound. This gate used to sit
    // after the sound, so a user who switched notifications off still got the
    // chime (Kalin, 2026-09-30).
    if (!m_notificationsEnabled) return;

    // Do Not Disturb means nothing at all -- no popup, no sound (Kalin,
    // 2026-10-02; it used to silence only the sound). Feedback about what the
    // user is doing right now is the one exception, and it stays silent below.
    if (m_doNotDisturb && !feedback) {
        // No title in the log: for chat it is the sender's name, and a who-
        // messaged-when timeline does not belong in a file people send to us.
        qInfo() << "NotificationManager: notification suppressed -- status is Do Not Disturb";
        return;
    }

    bool windowActive = m_window && m_window->isActiveWindow();

    // Play sound: always for cross-chat, only when unfocused for active chat --
    // but never in Do Not Disturb (a feedback toast gets here in DND, and is
    // silent), nor while another app has the mic (another app's call in the
    // user's headset). The popup below still shows.
    // Away alone does NOT silence it. See MicInUsePolicy.h.
    const bool wantSound = (alwaysSound || !windowActive) && m_soundId != "none";
    QString micUser;
    if (wantSound && m_doNotDisturb) {
        qInfo() << "NotificationManager: sound skipped -- status is Do Not Disturb";
    } else if (wantSound && talq::anotherAppUsingMic(&micUser)) {
        qInfo() << "NotificationManager: sound skipped -- mic in use by" << micUser;
    } else if (alwaysSound || !windowActive) {
        if (m_soundId == "system") {
            playSystemSound();
        } else if (m_soundId != "none") {
            playInternalSound();  // m_wavData holds the selected tone bytes
        }
    }

    // Always show popup for cross-chat messages (alwaysSound = true means different conversation)
    // Only skip for messages in the active conversation when window is focused
    if (alwaysSound || !windowActive) {
        emit desktopPopupRequested(title, message, token);
    }
}

// A connection fault, routed AROUND notify() on purpose.
//
// notify() is built for chat messages and its two rules are both wrong here:
//
//   * It plays a sound when the window is NOT focused -- which is precisely
//     the state this warning exists for. Worse, that sound is played before
//     the notifications-enabled gate and (for the default "chime" tone) via
//     PlaySound(SND_MEMORY), which this file documents as bypassing Focus
//     Assist. A connection warning that chimes through Do Not Disturb is the
//     exact complaint that got 0.51.6 withdrawn after one day.
//
//   * It DROPS the popup entirely when the window IS focused. For a chat
//     message that is right; you are already looking at it. For a fault it
//     means the one warning we are allowed to raise is silently swallowed for
//     anyone who keeps TalQ open on a second monitor -- which is the normal
//     posture for this app.
//
// So: never a sound, and shown whether or not the window is focused. Returns
// whether it actually went out, so the caller can avoid spending its
// once-per-fault budget on a notification the user never received.
//
// It still respects notificationsEnabled. A user who switched notifications
// off gets the tray disc instead, which is always-on and costs them nothing.
bool NotificationManager::notifyConnectionFault(const QString &title,
                                                const QString &message)
{
    return notifySilently(title, message);
}

bool NotificationManager::notifySilently(const QString &title, const QString &message)
{
    if (!m_notificationsEnabled)
        return false;
    // Do Not Disturb: nothing goes out, and the caller is told so (false) so a
    // once-per-fault budget is not spent on a popup nobody saw. No log line --
    // the health check asks every tick while a fault lasts.
    if (m_doNotDisturb)
        return false;
    emit desktopPopupRequested(title, message, QString());
    return true;
}

void NotificationManager::setNotifStyle(const QString &style)
{
    if (m_notifStyle != style) {
        m_notifStyle = style;
        emit notifStyleChanged();
    }
}

void NotificationManager::clearNotifications()
{
    m_unreadCount = 0;
    if (m_trayIcon) {
        m_trayIcon->setToolTip(talq::appDisplayName());
    }
}

void NotificationManager::updateUnreadCount(int count)
{
    if (count == m_unreadCount) return;
    m_unreadCount = count;

#ifdef Q_OS_WIN
    updateTaskbarOverlay(count);
#endif

    refreshTrayIcon();
}

// A connection fault worth interrupting the user about is showing, or has
// cleared. Unlike the unread badge this is NOT transient: it stays lit until
// the fault is actually fixed, because it is the only surface the user cannot
// dismiss. See AlertEscalationPolicy.h for which faults get here and when.
void NotificationManager::setConnectionAlarm(bool on, const QString &reason)
{
    if (on == m_connectionAlarm && reason == m_alarmReason) return;
    m_connectionAlarm = on;
    m_alarmReason = reason;
    refreshTrayIcon();
}

// The ONE writer of the tray icon and tooltip.
//
// It composites every overlay in one pass on purpose. Both the unread badge and
// the connection alarm start from m_baseIcon, so two independent writers would
// each erase the other's mark -- whichever ran last would win, and the bug
// would show up as "the alarm disappears when a message arrives", which is
// precisely when you least want it to.
void NotificationManager::refreshTrayIcon()
{
    if (!m_trayIcon) return;

    const bool hasBadge = m_unreadCount > 0;
    if (!hasBadge && !m_connectionAlarm) {
        m_trayIcon->setToolTip(talq::appDisplayName());
        m_trayIcon->setIcon(QIcon(":/logo.png"));
        return;
    }

    QPixmap icon = m_baseIcon;
    QPainter p(&icon);
    p.setRenderHint(QPainter::Antialiasing);

    if (hasBadge) {
        QString text = m_unreadCount > 99 ? "99+" : QString::number(m_unreadCount);
        QFont font;
        font.setPixelSize(m_unreadCount > 9 ? 11 : 13);
        font.setBold(true);
        QFontMetrics fm(font);
        int badgeW = qMax(16, fm.horizontalAdvance(text) + 6);
        int badgeH = 16;
        int bx = icon.width() - badgeW;
        int by = 0;

        p.setPen(Qt::NoPen);
        // Reuses CallStage/CallPipWidget's "universal end-call red" literal
        // rather than PainterTheme::danger (calm clay, themed) or unreadBadge
        // (teal, the in-app "this needs you" signal): this badge is OS chrome
        // painted onto a static tray icon outside the app window, with no
        // live PainterTheme access and no re-render hook on theme change, so
        // a theme-tracked colour would go stale the moment the user switches
        // themes without also changing their unread count. A fixed alert red
        // matches the existing precedent for exactly this class of surface
        // (see DESIGN.md's badge-story note) and every major OS/app tray
        // badge convention besides.
        p.setBrush(QColor(0xE2, 0x3B, 0x33));
        p.drawRoundedRect(bx, by, badgeW, badgeH, 8, 8);

        p.setFont(font);
        p.setPen(Qt::white);
        p.drawText(QRect(bx, by, badgeW, badgeH), Qt::AlignCenter, text);
    }

    if (m_connectionAlarm) {
        // A PAINTED DISC, never a glyph -- the house rule for every state
        // indicator, and doubly right here where the surface is 32px of OS
        // chrome and a text character would render as mush.
        //
        // Bottom-LEFT, because the unread badge owns the top-right and these
        // two must be readable at the same time: "you have 3 messages AND your
        // phone system is unreachable" is a completely ordinary state.
        const int d = 13;
        const int ax = 0;
        const int ay = icon.height() - d;
        p.setPen(QPen(Qt::white, 2));
        p.setBrush(QColor(0xE2, 0x3B, 0x33));
        p.drawEllipse(QRect(ax, ay, d, d));
    }
    p.end();

    m_trayIcon->setIcon(QIcon(icon));

    // Tooltip: the fault outranks the unread count. A user hovering a tray icon
    // that has turned red is asking "what is wrong", not "how many messages".
    if (m_connectionAlarm && !m_alarmReason.isEmpty())
        m_trayIcon->setToolTip(talq::appDisplayName() + QStringLiteral(" — %1").arg(m_alarmReason));
    else if (m_connectionAlarm)
        m_trayIcon->setToolTip(talq::appDisplayName() + QStringLiteral(" — connection problem"));
    else
        m_trayIcon->setToolTip(talq::appDisplayName() + QString(" — %1 unread").arg(m_unreadCount));
}

#ifdef Q_OS_WIN
// QImage → HICON via CreateIconIndirect. Caller owns the returned HICON and
// must call DestroyIcon(). We feed CreateDIBSection with BI_BITFIELDS to get
// 32bpp ARGB with explicit channel masks; this is the path Windows actually
// alpha-blends correctly when used as a taskbar overlay icon.
static HICON QImageToHICON(const QImage &src)
{
    QImage img = src.convertToFormat(QImage::Format_ARGB32_Premultiplied);

    BITMAPV5HEADER bi = {};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = img.width();
    bi.bV5Height = -img.height();   // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    HDC hdc = GetDC(nullptr);
    void *bits = nullptr;
    HBITMAP hbmColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi),
                                         DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hbmColor || !bits) {
        if (hbmColor) DeleteObject(hbmColor);
        return nullptr;
    }
    memcpy(bits, img.constBits(), img.sizeInBytes());

    // Empty 1bpp mask — Windows ignores it for 32bpp icons but ICONINFO requires it.
    HBITMAP hbmMask = CreateBitmap(img.width(), img.height(), 1, 1, nullptr);

    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmColor = hbmColor;
    ii.hbmMask = hbmMask;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(hbmColor);
    DeleteObject(hbmMask);
    return icon;
}

void NotificationManager::updateTaskbarOverlay(int count)
{
    if (!m_window) return;

    // Lazily create the ITaskbarList3 instance. Qt's windows platform plugin
    // initializes COM in apartment-threaded mode for us, so CoCreateInstance
    // just works here.
    if (!m_taskbar) {
        HRESULT hr = CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_ITaskbarList3, reinterpret_cast<void**>(&m_taskbar));
        if (FAILED(hr) || !m_taskbar) {
            qWarning() << "NotificationManager: failed to create ITaskbarList3, hr=" << hr;
            return;
        }
        if (FAILED(m_taskbar->HrInit())) {
            m_taskbar->Release();
            m_taskbar = nullptr;
            return;
        }
    }

    HWND hwnd = reinterpret_cast<HWND>(m_window->winId());
    if (!hwnd) return;

    if (count <= 0) {
        HRESULT hr = m_taskbar->SetOverlayIcon(hwnd, nullptr, L"");
        qInfo() << "TalQ taskbar overlay: cleared, hwnd="
                << reinterpret_cast<quintptr>(hwnd)
                << "hr=0x" + QString::number(static_cast<quint32>(hr), 16);
        return;
    }

    // Render a 16×16 red badge with the count. Windows scales the overlay
    // to fit the taskbar icon, so 16×16 is plenty for HiDPI displays too.
    QImage img(16, 16, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    {
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        // Same fixed alert red as the tray icon badge above -- see the
        // comment there for why this stays theme-independent.
        p.setBrush(QColor(0xE2, 0x3B, 0x33));
        p.drawEllipse(QRect(0, 0, 16, 16));

        const QString text = count > 99 ? QStringLiteral("99+") : QString::number(count);
        QFont font;
        font.setPixelSize(count > 99 ? 8 : (count > 9 ? 10 : 11));
        font.setBold(true);
        p.setFont(font);
        p.setPen(Qt::white);
        p.drawText(img.rect(), Qt::AlignCenter, text);
    }

    HICON icon = QImageToHICON(img);
    const std::wstring desc = QString("%1 unread").arg(count).toStdWString();
    HRESULT hr = m_taskbar->SetOverlayIcon(hwnd, icon, desc.c_str());
    qInfo() << "TalQ taskbar overlay: count=" << count
            << "hwnd=" << reinterpret_cast<quintptr>(hwnd)
            << "icon=" << (icon != nullptr)
            << "hr=0x" + QString::number(static_cast<quint32>(hr), 16);
    if (icon) DestroyIcon(icon);
}
#endif

void NotificationManager::reapplyTaskbarOverlay()
{
#ifdef Q_OS_WIN
    // Push the current count onto the (possibly freshly-created) taskbar
    // button. Deliberately bypasses updateUnreadCount()'s change guard: the
    // count hasn't changed, the button has.
    updateTaskbarOverlay(m_unreadCount);
#endif
}

void NotificationManager::setSoundId(const QString &id)
{
    if (m_soundId == id) return;
    m_soundId = id;
    loadSoundForId(m_soundId);
    QSettings s("TalQ", "TalQ");
    s.beginGroup("Notifications");
    s.setValue("soundId", m_soundId);
    s.endGroup();
    emit soundIdChanged();
}

void NotificationManager::playCurrentSound()
{
    // Audition helper for the Settings dropdown — silent for none/system
    // pick (system would just fire the OS sound; we keep audition to the
    // bundled tones so it's a clear "this is the tone" preview).
    if (m_soundId == "none" || m_soundId == "system") return;
    playInternalSound();
}

void NotificationManager::setCountMutedChats(bool v)
{
    if (m_countMutedChats == v) return;
    m_countMutedChats = v;
    QSettings s("TalQ", "TalQ");
    s.beginGroup(QStringLiteral("Notifications"));
    s.setValue(QStringLiteral("countMuted"), v);
    s.endGroup();
    emit countMutedChatsChanged();
}

void NotificationManager::setNotificationsEnabled(bool v)
{
    if (m_notificationsEnabled != v) {
        m_notificationsEnabled = v;
        // The single writer of Notifications/enabled: the Settings checkbox and the tray action
        // both land here, so whichever the user used, the choice survives a restart.
        QSettings s("TalQ", "TalQ");
        talq::saveNotificationsEnabled(s, v);
        emit notificationsEnabledChanged();
    }
}
