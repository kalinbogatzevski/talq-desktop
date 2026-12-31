#include "SettingsDialog.h"
#include "core/Accounts.h"
#include "core/TopicView.h"
#include "core/Organisation.h"

#include "core/CtiService.h"
#include "core/ShiftStatusService.h"

#include <QLineEdit>
#include "painter/PainterTheme.h"
#include "painter/ChatPattern.h"
#include "core/MediaDeviceManager.h"
#include "core/Diagnostics.h"
#include "core/NotificationManager.h"
#include "core/ChatSoundLogic.h"
#include "core/CallManager.h"
#include "core/EntryController.h"
#include "core/TalqLog.h"
#include "core/AppSettings.h"
#include "core/AuthManager.h"
#include "core/BackgroundEngine.h"
#include "core/EncodeTier.h"
#include "core/MicTester.h"
#include "BgPreviewSource.h"
#include "OrganisationDialog.h"
#include "PhoneAppDialog.h"
#include "SettingsParts.h"
#include "core/org/OrgLogin.h"
#include <QPainter>

#include "core/Version.h"

#include <QApplication>
#include <QGuiApplication>
#include <QScreen>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFileDialog>
#include <QFileInfo>
#include <QFile>
#include <QDir>
#include <QUrl>
#include <QDateTime>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QPushButton>
#include "ui/InterfaceZoom.h"
#include <QDesktopServices>
#include <QFont>
#include <QListWidget>
#include <QMenu>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QStandardPaths>
#include <QTimer>
#include "SearchFieldClear.h"
#include <QImageReader>
#include <QShortcut>
#include <QElapsedTimer>
#include <memory>
#include <QPaintEvent>
#include <QScreen>

#include "TitleBarTint.h"

#include "CodenameBlurb.h"   // codenameBlurb() — shared with MainWindow's codename pill

// A small horizontal mic-test level meter: a calm track with a fill that
// tracks the live capture level (green, warming to amber then red near the
// top) plus a slowly-decaying peak tick. No Q_OBJECT — pure paint, driven by
// setLevel() from MicTester. Green/amber/red here are functional level
// semantics (like an audio VU), not theme chrome.
class MicLevelBar : public QWidget
{
public:
    explicit MicLevelBar(QWidget *parent = nullptr) : QWidget(parent)
    {
        setFixedHeight(10);
    }
    void setLevel(double v)
    {
        m_level = qBound(0.0, v, 1.0);
        m_peak  = (m_level > m_peak) ? m_level : qMax(0.0, m_peak - 0.04);
        update();
    }
protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        const qreal rad = r.height() / 2.0;
        p.setPen(Qt::NoPen);
        QColor track = palette().color(QPalette::Mid); track.setAlphaF(0.35);
        p.setBrush(track);
        p.drawRoundedRect(r, rad, rad);
        if (m_level > 0.001) {
            QRectF f = r; f.setWidth(r.width() * m_level);
            const QColor c = (m_level < 0.7) ? QColor(0x35, 0xC7, 0x59)
                           : (m_level < 0.9) ? QColor(0xE8, 0xB3, 0x39)
                                             : QColor(0xE0, 0x5A, 0x4F);
            p.setBrush(c);
            p.drawRoundedRect(f, rad, rad);
        }
        if (m_peak > 0.02) {
            const qreal x = r.left() + r.width() * m_peak;
            QColor pk = palette().color(QPalette::Text); pk.setAlphaF(0.6);
            p.setPen(QPen(pk, 1.5));
            p.drawLine(QPointF(x, r.top() + 1), QPointF(x, r.bottom() - 1));
        }
    }
private:
    double m_level = 0.0;
    double m_peak  = 0.0;
};

// A small piece of the chat's ground with the pattern on it, for the Chat
// background picker. Drawn stronger than in a chat so it shows at this size.
static QPixmap chatPatternSwatch(ChatPattern::Kind kind, const PainterTheme &th,
                                 const QSize &logical, qreal dpr)
{
    QPixmap pm((QSizeF(logical) * dpr).toSize());
    pm.setDevicePixelRatio(dpr);
    pm.fill(th.bgPrimary);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    const bool paper = th.theme == PainterTheme::Theme::Paper;
    ChatPattern::paint(p, QSizeF(logical), kind, th.textPrimary,
                       ChatPattern::inkAlpha(paper) * 2.5, dpr);
    QColor edge = th.textPrimary;
    edge.setAlpha(60);
    p.setPen(edge);
    p.setBrush(Qt::NoBrush);
    p.drawRect(QRectF(0.5, 0.5, logical.width() - 1.0, logical.height() - 1.0));
    return pm;
}

// The active theme as persisted by the picker (same key MainWindow reads),
// so the Background tab's hand-styled chrome is tinted with the user's
// chosen theme instead of a fixed teal/gray.
static PainterTheme activeTheme()
{
    QSettings s("TalQ", "TalQ");
    s.beginGroup("Theme");
    const QString tid = s.value("theme",
        PainterTheme::themeId(PainterTheme::Theme::Vivid)).toString();
    s.endGroup();
    return PainterTheme(PainterTheme::themeFromId(tid, PainterTheme::Theme::Vivid));
}

// Re-style the Background tab's two hand-rolled chrome widgets from the
// active PainterTheme. The live-preview placeholder uses a recessed ground
// (one step down the warm ladder) + secondary text; the image grid marks
// the selected thumbnail with an accent tint + accent border + primary
// text and lifts hovered items by one ladder step. Re-applied on
// ApplicationPaletteChange so a live theme switch retints both. The mic
// test's level-meter colours are functional (VU semantics) and live in
// MicLevelBar — untouched here.
static void styleBackgroundChrome(QLabel *previewLabel, QListWidget *imageGrid)
{
    const PainterTheme th = activeTheme();
    auto n = [](const QColor &c) { return c.name(QColor::HexRgb); };
    // Pre-blend the accent over the surface ground so the selected-tile fill
    // is a calm solid tint (no alpha in the stylesheet), matching the
    // TopicTabBar selected-chip idiom.
    auto blend = [](const QColor &fg, const QColor &bg, double a) {
        return QColor(int(fg.red()   * a + bg.red()   * (1 - a)),
                      int(fg.green() * a + bg.green() * (1 - a)),
                      int(fg.blue()  * a + bg.blue()  * (1 - a)));
    };

    if (previewLabel) {
        previewLabel->setStyleSheet(QStringLiteral(
            "QLabel { background:%1; border-radius:6px; color:%2; }")
            .arg(n(th.bgSidebar), n(th.textSecondary)));
    }
    if (imageGrid) {
        imageGrid->setStyleSheet(QStringLiteral(
            "QListWidget { background:transparent; }"
            "QListWidget::item { "
            "  border:2px solid transparent; "
            "  border-radius:6px; "
            "  padding:4px; }"
            "QListWidget::item:hover { "
            "  background:%1; }"
            "QListWidget::item:selected { "
            "  border:2px solid %2; "
            "  background:%3; "
            "  color:%4; }")
            .arg(n(th.bgHover),
                 n(th.accent),
                 n(blend(th.accent, th.bgSurface, 0.18)),
                 n(th.textPrimary)));
    }
}

using talq::settingsui::Combo;
using talq::settingsui::NavButton;
using talq::settingsui::Row;
using talq::settingsui::Section;
using talq::settingsui::Switch;
using talq::settingsui::ThemeCards;

SettingsDialog::SettingsDialog(
    MediaDeviceManager *deviceManager,
    NotificationManager *notifications,
    AppSettings *appSettings,
    AuthManager *auth,
    QWidget *parent)
    : QDialog(parent)
    , m_deviceManager(deviceManager)
    , m_notifications(notifications)
    , m_appSettings(appSettings)
    , m_auth(auth)
    , m_settings("TalQ", "TalQ")
{
    setWindowTitle(tr("Settings"));
    buildWindow();

    // Connect device manager signals to refresh combos
    connect(m_deviceManager, &MediaDeviceManager::devicesChanged, this, &SettingsDialog::populateDeviceCombos);
    connect(m_deviceManager, &MediaDeviceManager::devicesChanged, this, [this]() { if (m_cameraShown) syncBgPreview(); });

    // Disable mouse-wheel scrolling on EVERY QComboBox in the dialog.
    // Reasoning is the same as for the BG mode combo: wheel-while-
    // hovering can silently change a selection if the save handler is
    // wired to activated() (click-only), which several of our combos
    // are. The eventFilter at this dialog level returns true for any
    // QEvent::Wheel that arrives at a QComboBox - one filter, all
    // combos covered (including ones added in the future).
    for (auto *combo : findChildren<QComboBox *>())
        combo->installEventFilter(this);
}

// The sections on the left, all of them, always; the open one on the right, in one scrolling column. A
// search shows the settings that match from every section, under the sections' names.
void SettingsDialog::buildWindow()
{
    setMinimumSize(560, 460);

    auto *root = new QHBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    m_nav = new QWidget(this);
    m_nav->setObjectName(QStringLiteral("settingsNav"));
    m_nav->setAttribute(Qt::WA_StyledBackground);
    auto *nav = new QVBoxLayout(m_nav);
    nav->setContentsMargins(8, 12, 8, 10);
    nav->setSpacing(2);
    m_find = new QLineEdit(m_nav);
    m_find->setPlaceholderText(tr("Search settings"));
    m_find->setAccessibleName(tr("Search settings"));
    m_find->setFixedHeight(34);
    talq::searchclear::attach(m_find, activeTheme());
    m_find->installEventFilter(this);
    connect(m_find, &QLineEdit::textChanged, this, &SettingsDialog::search);
    nav->addWidget(m_find);
    nav->addSpacing(8);

    auto *column = new QWidget;
    auto *columnLayout = new QVBoxLayout(column);
    columnLayout->setContentsMargins(32, 24, 32, 24);
    columnLayout->setSpacing(0);

    const auto section = [&](Page page, const QString &glyph, const QString &title, const QString &about) {
        auto *s = new Section(title, about);
        s->setMaximumWidth(660);
        auto *b = new NavButton(glyph, title, m_nav);
        connect(b, &QPushButton::clicked, this, [this, page]() { openPage(page); });
        nav->addWidget(b);
        columnLayout->addWidget(s);
        m_pages.append({ page, s, b });
    };
    section(Page::Appearance,    QStringLiteral("\uE790"), tr("Appearance"),      tr("How TalQ looks."));
    section(Page::Notifications, QStringLiteral("\uEA8F"), tr("Notifications"),   tr("When TalQ calls for your attention."));
    section(Page::Sound,         QStringLiteral("\uE720"), tr("Sound"),           tr("Microphone and speaker for calls."));
    section(Page::Camera,        QStringLiteral("\uE714"), tr("Camera"),          tr("Your picture in calls, and what is behind you."));
    section(Page::Sharing,       QStringLiteral("\uE7F4"), tr("Screen sharing"),  tr("What others see when you share your screen."));
    section(Page::Phone,         QStringLiteral("\uE717"), tr("ERP pairing"),     tr("Who is calling your office phone, and who is on shift."));
    section(Page::StartClose,    QStringLiteral("\uE7E8"), tr("Start and close"), tr("What happens when TalQ opens and closes."));
    section(Page::Sync,          QStringLiteral("\uE895"), tr("Sync"),            tr("The same TalQ on all your devices, through your own Nextcloud server."));
    section(Page::Updates,       QStringLiteral("\uE896"), tr("Updates"),         tr("New versions of TalQ."));
    section(Page::Account,       QStringLiteral("\uE77B"), tr("Account"),         tr("Where you are signed in."));
    section(Page::Help,          QStringLiteral("\uE897"), tr("Help"),            tr("When something does not work."));

    m_nothing = new QLabel(tr("No setting with that word. Try another one, for example \"sound\"."));
    m_nothing->setProperty("role", "rowDesc");
    m_nothing->hide();
    columnLayout->addWidget(m_nothing);
    columnLayout->addStretch(1);

    nav->addStretch(1);
    m_version = new QLabel(m_nav);
    m_version->setProperty("role", "rowDesc");
    m_version->setContentsMargins(12, 0, 0, 0);
#ifdef TALQ_PRERELEASE
    m_version->setText(tr("TalQ %1 beta").arg(QString::fromLatin1(talq::appVersion())));
#else
    m_version->setText(tr("TalQ %1").arg(QString::fromLatin1(talq::appVersion())));
#endif
    nav->addWidget(m_version);

    buildAppearance();
    buildNotifications();
    buildSound();
    buildCamera();
    buildBackground();
    buildSharing();
    buildPhone();
    buildStartClose();
    buildSync();
    buildUpdates();
    buildAccount();
    buildHelp();

    m_scroll = new QScrollArea(this);
    m_scroll->setWidget(column);
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    root->addWidget(m_nav);
    root->addWidget(m_scroll, 1);
    restyle();

    auto *find = new QShortcut(QKeySequence::Find, this);
    connect(find, &QShortcut::activated, this, [this]() { m_find->show(); m_find->setFocus(); m_find->selectAll(); });

    // The size it was left at, never larger than the screen it opens on.
    QSize size = m_settings.value(QStringLiteral("WindowGeometry/settingsSize"), QSize(880, 660)).toSize();
    if (const QScreen *screen = parentWidget() ? parentWidget()->screen() : QGuiApplication::primaryScreen())
        size = size.boundedTo(screen->availableGeometry().size() - QSize(40, 80));
    resize(size.expandedTo(minimumSize()));
    openPage(Page::Appearance);
}

Section *SettingsDialog::page(Page p) const
{
    for (const PageEntry &e : m_pages)
        if (e.page == p) return e.section;
    return nullptr;
}

void SettingsDialog::openPage(Page p)
{
    m_page = p;
    if (!m_find->text().isEmpty()) m_find->clear();   // shows the sections by itself (search)
    else                           showPages();
    m_scroll->verticalScrollBar()->setValue(0);
}

void SettingsDialog::search(const QString &) { showPages(); }

void SettingsDialog::showPages()
{
    const QString query = m_find->text().trimmed();
    int total = 0;
    for (const PageEntry &e : std::as_const(m_pages)) {
        const int hits = query.isEmpty() ? 0 : e.section->hits(query);
        total += hits;
        e.section->setQuery(query);
        e.section->setVisible(query.isEmpty() ? e.page == m_page : hits > 0);
        e.button->setHits(query.isEmpty() ? -1 : hits);
        e.button->setChecked(e.page == m_page);
    }
    m_nothing->setVisible(!query.isEmpty() && total == 0);
    layoutNav();
    syncDevices();
}

// The microphone and the camera are open only in their own section, and never for a search: its first
// letter matches half the settings, and the camera's light would go on for somebody looking for the theme.
void SettingsDialog::syncDevices()
{
    if (!isVisible() || m_deferredDeviceStart) return;   // startDeferredDevices() comes back here
    const bool searching = !m_find->text().trimmed().isEmpty();
    if (m_micTester && m_micLevel) {
        const bool wanted = !searching && m_page == Page::Sound;
        if (wanted && !m_micTesting)      m_micTester->start(m_deviceManager->selectedInputDeviceId());
        else if (!wanted && m_micTesting) m_micTester->stop();
        m_micTesting = wanted;
    }
    const bool camera = !searching && m_page == Page::Camera;
    if (camera != m_cameraShown) {
        m_cameraShown = camera;
        if (camera) loadBackgroundPictures();
        syncBgPreview();
    }
}

// The bundled pictures are large photographs: read small, and not before the section that shows them is
// opened, so that Settings itself opens at once.
void SettingsDialog::loadBackgroundPictures()
{
    for (int i = 0; i < m_bgImageGrid->count(); ++i) {
        QListWidgetItem *item = m_bgImageGrid->item(i);
        const QString path = item->data(Qt::UserRole).toString();
        if (!path.startsWith(QLatin1String(":/")) || !item->icon().isNull()) continue;
        QImageReader reader(path);
        reader.setScaledSize(reader.size().scaled(QSize(240, 136), Qt::KeepAspectRatioByExpanding));
        const QImage img = reader.read();
        if (img.isNull())
            qWarning() << "SettingsDialog: bundled background failed to load:" << path << reader.errorString();
        else
            item->setIcon(QIcon(QPixmap::fromImage(img)));
    }
}

void SettingsDialog::restyle()
{
    const PainterTheme t = activeTheme();
    const auto hx = [](const QColor &c) { return c.name(QColor::HexRgb); };
    m_nav->setStyleSheet(QStringLiteral(
        "QWidget#settingsNav { background: %1; border-right: 1px solid %2; }").arg(hx(t.bgSidebar), hx(t.divider)));
    m_find->setStyleSheet(QStringLiteral(
        "QLineEdit { background: %1; color: %2; border: 1px solid %3; border-radius: 8px; padding: 0 10px;"
        "  font-size: 13px; }"
        "QLineEdit:focus { border-color: %4; }")
        .arg(hx(t.bgSurface), hx(t.textPrimary), hx(t.textMuted), hx(t.accent))
        + talq::settingsui::controlSheet(t));
    m_scroll->setStyleSheet(talq::settingsui::controlSheet(t));
    talq::searchclear::retint(m_find, t);
    m_bgBlurStrengthSlider->setStyleSheet(QStringLiteral(
        "QSlider { min-height: 24px; }"
        "QSlider::groove:horizontal { height: 4px; border-radius: 2px; background: %1; }"
        "QSlider::sub-page:horizontal { height: 4px; border-radius: 2px; background: %2; }"
        "QSlider::handle:horizontal { width: 16px; height: 16px; margin: -6px 0; border-radius: 8px; background: %2; }")
        .arg(hx(t.divider), hx(t.accent)));
    talq::tintTitleBar(this, t);
}

void SettingsDialog::resizeEvent(QResizeEvent *event)
{
    QDialog::resizeEvent(event);
    layoutNav();
}

void SettingsDialog::layoutNav()
{
    if (!m_nav || !m_version) return;   // the first size comes while the window is being built
    // In a narrow window the sections are icons, so the settings keep their room. Except while
    // searching: the field needs the width, and the sections say where the matches are.
    const bool compact = width() < 720 && !m_find->hasFocus() && m_find->text().isEmpty();
    m_nav->setFixedWidth(compact ? 56 : 226);
    m_find->setVisible(!compact);
    m_version->setVisible(!compact);
    for (const PageEntry &e : std::as_const(m_pages)) e.button->setCompact(compact);
}

void SettingsDialog::selectBackground() { openPage(Page::Camera); }
void SettingsDialog::selectPhone() { openPage(Page::Phone); }
void SettingsDialog::selectNotifications() { openPage(Page::Notifications); }

void SettingsDialog::setUpdateNowStatus(const QString &text)
{
    // 0.52.14 — MainWindow reports the manual "Update now" outcome here. Show it,
    // then auto-revert to the actionable label (covers "You're up to date" /
    // "Couldn't check"; on a real install the app restarts before this fires).
    if (!m_updateNowBtn) return;
    m_updateNowBtn->setText(text);
    QTimer::singleShot(4000, this, [this]() {
        if (!m_updateNowBtn) return;
        m_updateNowBtn->setText(tr("Update now"));
        m_updateNowBtn->setEnabled(true);
    });
}

void SettingsDialog::refresh()
{
    // Re-scan devices ONLY if we have never enumerated. The GstDeviceMonitor
    // scan OPENS the camera to read its caps, which cold-loads the MediaFoundation
    // Frame-Server + camera driver DLLs (they unload after each scan) and holds
    // the Windows loader lock for ~5 s — that was THE Settings-open freeze, on
    // EVERY open (the scan ran every time). The live hotplug monitor already
    // keeps the device lists current between opens, so a per-open re-scan is
    // pure cost. First population happens at startup (behind the splash) and on
    // real device hotplug — never on the UI-blocking Settings-open path.
    if (!m_deviceManager->hasEnumerated())
        m_deviceManager->refreshAsync();
    populateDeviceCombos();
    loadNotificationSettings();
    loadGeneralSettings();

    // Account tab
    if (m_auth) {
        m_accountRow->setDesc(m_auth->displayName());
        m_serverRow->setDesc(tr("%1, Nextcloud %2, Talk %3")
                                 .arg(m_auth->serverUrl(), m_auth->nextcloudVersion(), m_auth->talkVersion()));
    }
    refreshConnectedThrough();
    refreshEntryOffers();
}

void SettingsDialog::setEntryController(EntryController *entries)
{
    // Called once, after construction (MainWindow::ensureSettingsDialog).
    m_entries = entries;
    if (entries)
        connect(entries, &EntryController::statusChanged, this, &SettingsDialog::refreshConnectedThrough);
    refreshConnectedThrough();
}

void SettingsDialog::refreshConnectedThrough()
{
    if (!m_connectedThroughLabel)
        return;
    // The address above stays the account's own (the canonical server, spec 5.12);
    // this names the door only while one carries the traffic. On home, and for every
    // account without doors, the line is not there at all.
    const QString door = m_entries ? m_entries->activeDoorHost() : QString();
    m_connectedThroughLabel->setText(door.isEmpty() ? QString() : tr("via %1").arg(door));
    m_connectedThroughLabel->setVisible(!door.isEmpty());
}

void SettingsDialog::refreshEntryOffers()
{
    auto *box = m_entryOffers ? qobject_cast<QVBoxLayout *>(m_entryOffers->layout()) : nullptr;
    if (!box)
        return;
    // The Use click that rebuilds the rows runs inside one of them: deleteLater.
    while (QLayoutItem *item = box->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    // Spec 5.15 rule 2: every door the organisation's applied brand file lists and the
    // user has not accepted is offered here, quietly, and nowhere else: one added by a
    // refresh, those of an organisation taken over from a retired branded install, and
    // those of a file an older build stored. Only for the organisation's own server: a
    // door is never used for another account (5.2). Use accepts exactly that door; it
    // is used from then on, with no sign-out and no restart.
    Organisation *org = Organisation::instance();
    QStringList doors;
    if (org && org->isActive() && m_auth && talq::org::sameServer(org->server(), m_auth->serverUrl()))
        doors = org->entriesToAccept();
    for (const QString &door : doors) {
        auto *row = new QWidget(m_entryOffers);
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(8);
        auto *text = new QLabel(tr("Another way in: %1").arg(OrganisationDialog::hostHtml(door)), row);
        text->setTextFormat(Qt::RichText);
        text->setWordWrap(true);
        text->setProperty("role", "muted");
        auto *use = new QPushButton(tr("Use"), row);
        use->setProperty("variant", "ghost");
        use->setCursor(Qt::PointingHandCursor);
        connect(use, &QPushButton::clicked, this, [door]() {
            if (Organisation *o = Organisation::instance())
                o->acceptEntries(QStringList{door});
        });
        rowLayout->addWidget(text, 1);
        rowLayout->addWidget(use);
        box->addWidget(row);
    }
    m_entryOffers->setVisible(!doors.isEmpty());
}

void SettingsDialog::buildSound()
{
    Section *sound = page(Page::Sound);

    m_micCombo = new Combo;
    connect(m_micCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int idx) {
        m_deviceManager->setSelectedAudioInput(idx);
        // Re-point the live test at the newly chosen device.
        if (m_micTester && m_micTesting)
            m_micTester->start(m_deviceManager->selectedInputDeviceId());
    });
    sound->add(tr("Microphone"), QString(), m_micCombo, tr("mic input headset"));

    // Live mic test: a level meter that moves when you speak, so you can
    // confirm the selected device actually captures (the lowest-friction
    // "is my mic working?" check). Fed by a MicTester capture pipeline on the
    // selected device; started/stopped with the dialog (showEvent/hideEvent).
    m_micLevel = new MicLevelBar;
    sound->add(tr("Try it"), tr("Speak: the bar moves when the microphone works."), m_micLevel, tr("test level"));
    m_micTester = new MicTester(this);
    connect(m_micTester, &MicTester::level, this, [this](double v) {
        if (m_micLevel) m_micLevel->setLevel(v);
    });

    m_speakerCombo = new Combo;
    connect(m_speakerCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int idx) { m_deviceManager->setSelectedAudioOutput(idx); });
    sound->add(tr("Speaker"), QString(), m_speakerCombo, tr("output headphones"));

    sound->heading(tr("Clear speech"));

    m_noiseSuppression = new Switch;
    m_noiseSuppression->setToolTip(
        tr("Filter background noise from your microphone during calls "
           "(applies to the next call)."));
    m_settings.beginGroup("Audio");
    m_noiseSuppression->setChecked(
        m_settings.value("noiseSuppression", true).toBool());
    m_settings.endGroup();
    connect(m_noiseSuppression, &QCheckBox::toggled, this, [this](bool checked) {
        m_settings.beginGroup("Audio");
        m_settings.setValue("noiseSuppression", checked);
        m_settings.endGroup();
    });
    sound->add(tr("Noise suppression"), tr("Filters fans, keyboards and traffic out of your voice. From the next call on."), m_noiseSuppression);

    m_autoGainControl = new Switch;
    m_autoGainControl->setToolTip(
        tr("Automatically level your microphone volume so you stay at a "
           "consistent loudness (applies to the next call)."));
    m_settings.beginGroup("Audio");
    m_autoGainControl->setChecked(
        m_settings.value("audioAutoGainControl", true).toBool());
    m_settings.endGroup();
    connect(m_autoGainControl, &QCheckBox::toggled, this, [this](bool checked) {
        m_settings.beginGroup("Audio");
        m_settings.setValue("audioAutoGainControl", checked);
        m_settings.endGroup();
    });
    sound->add(tr("Automatic volume"), tr("Keeps your voice at a steady level, so quiet speech is heard. From the next call on."), m_autoGainControl, tr("gain loudness"));

    m_echoCancellation = new Switch;
    m_echoCancellation->setToolTip(
        tr("Stop the people you call from hearing their own voice echoed back "
           "when you use speakers instead of a headset (applies to the next call)."));
    m_settings.beginGroup("Audio");
    m_echoCancellation->setChecked(
        m_settings.value("echoCancellation", true).toBool());
    m_settings.endGroup();
    connect(m_echoCancellation, &QCheckBox::toggled, this, [this](bool checked) {
        // A FOOTGUN WITH INVERTED INCENTIVES — confirm before disabling.
        //
        // Whoever unticks this box suffers NOTHING: echo is heard by the people they
        // call, who cannot fix it from their side and cannot even see that it is off.
        // One silent click here can make every future call sound broken to everyone
        // else, and the person responsible never hears it.
        //
        // Measured 2026-08-12, which removes the usual reason to want it off: with AEC
        // on, our send path suppresses echo 8-14 dB BELOW the room's noise floor AND
        // preserves the near-end talker during double-talk (+1.23 dB — the voice comes
        // through slightly LOUDER, not ducked). Turning it off buys no audio quality;
        // it only exports a defect to whoever you call.
        if (!checked) {
            const auto answer = QMessageBox::warning(
                this, tr("Turn off echo cancellation?"),
                tr("<b>You will not hear the problem this causes — the people you call "
                   "will.</b><br><br>"
                   "With echo cancellation off, everyone you call hears their own voice "
                   "echoed back from your microphone. They cannot fix it from their side, "
                   "and they have no way to see that you have switched it off.<br><br>"
                   "It costs you nothing to leave on: it removes your speakers from your "
                   "microphone without making your own voice any quieter.<br><br>"
                   "Only turn this off if your headset or audio hardware already cancels "
                   "echo itself."),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
            if (answer != QMessageBox::Yes) {
                // Restore without re-entering this handler.
                QSignalBlocker block(m_echoCancellation);
                m_echoCancellation->setChecked(true);
                return;
            }
        }
        m_settings.beginGroup("Audio");
        m_settings.setValue("echoCancellation", checked);
        m_settings.endGroup();
    });
    sound->add(tr("Echo cancellation"), tr("Keeps the people you call from hearing themselves. From the next call on."), m_echoCancellation, tr("speakers"));

    sound->add(tr("Something missing?"), tr("Looks for microphones, speakers and cameras again."),
               makeRefreshButton(), tr("refresh devices"));
}

QPushButton *SettingsDialog::makeRefreshButton()
{
    auto *b = new QPushButton(tr("Look again"));
    b->setProperty("variant", "default");
    connect(b, &QPushButton::clicked, m_deviceManager, &MediaDeviceManager::refreshAsync);
    return b;
}

void SettingsDialog::buildCamera()
{
    Section *camera = page(Page::Camera);

    m_cameraCombo = new Combo;
    connect(m_cameraCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int idx) {
                m_deviceManager->setSelectedVideoInput(idx);
                populateCameraQualityCombo();  // capabilities are per-camera
                syncBgPreview();
            });
    camera->add(tr("Camera"), QString(), m_cameraCombo, tr("webcam"));

    // Real per-camera capability list (resolution × fps × format), not
    // fixed 1080p/720p presets. "Auto" = the absolute best mode the
    // device advertises (#126).
    m_cameraQualityCombo = new Combo;
    connect(m_cameraQualityCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int) {
                m_deviceManager->setCameraQualityChoice(
                    m_cameraQualityCombo->currentData().toString());
            });
    camera->add(tr("Quality"), tr("Automatic picks the best your camera can do."), m_cameraQualityCombo, tr("resolution frame rate"));

    // Turns the camera's own "auto-exposure priority" off while it is on in a
    // call (CameraExposurePriority.h): with it on, a webcam in a dim room
    // lengthens its exposure and drops its frame rate (measured: ~8 fps against
    // ~19 fps with it off). Kept per camera; filled in populateCameraQualityCombo.
    // Applies to a running call at once (CallManager listens).
    m_keepFullFpsCheck = new Switch;
    connect(m_keepFullFpsCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_deviceManager->setKeepFullFpsInDimLight(on);
    });
    camera->add(tr("Smooth picture in dim light"), tr("The camera does not slow down to brighten a dark room. The picture may be darker."), m_keepFullFpsCheck, tr("fps frame rate"));

}

void SettingsDialog::buildSharing()
{
    Section *share = page(Page::Sharing);

    // #72 — screen-share monitor border toggle. The thin frame around a
    // full-screen share is on by default as a "you are sharing" signal;
    // users who find it distracting (the loud-green-frame complaint) switch
    // it off here. Window/app shares never draw a frame regardless.
    m_ssBorderCheck = new Switch;
    m_ssBorderCheck->setToolTip(
        tr("Draw a thin border around the screen you are sharing. Only applies "
           "to full-screen shares; sharing a single window never shows a "
           "border."));
    {
        QSettings vs("TalQ", "TalQ");
        m_ssBorderCheck->setChecked(
            vs.value("Video/screenShareBorder", true).toBool());
    }
    connect(m_ssBorderCheck, &QCheckBox::toggled, this, [](bool checked) {
        QSettings("TalQ", "TalQ").setValue("Video/screenShareBorder", checked);
    });
    share->add(tr("Border around the shared screen"), tr("So you always see what is shared. A single window never gets one."), m_ssBorderCheck, tr("frame"));

    // 0.41.4-beta — Presentation mode + Maximum send resolution. The
    // 0.41.0 combo exposed 720p/1080p/1440p/2160p unconditionally; a
    // field report ("both streams froze mid-call at 22.69 Mbps") made
    // it clear that 2K/4K saturate residential uplinks on BOTH ends
    // and are not safe defaults for casual calls. We now gate the
    // high tiers behind an explicit "Presentation mode" checkbox.
    // No intrinsic label text: makeSettingRow() supplies the name in the
    // left column and right-aligns the bare indicator. A text label here
    // would render a SECOND (wide) caption inside the narrow control column
    // that overflows left and collides with the row name — the "checkboxes
    // overlapping" report.
    auto *presentationCheck = new Switch;
    auto *resCombo = new Combo;

    auto repopulateRes = [resCombo](bool presentationMode, int currentSaved) {
        resCombo->blockSignals(true);
        resCombo->clear();
        resCombo->addItem(tr("720p, for most connections"),  720);
        resCombo->addItem(tr("1080p, needs a fast upload"),  1080);
        if (presentationMode) {
            resCombo->addItem(tr("1440p (2K)"),    1440);
            resCombo->addItem(tr("2160p (4K)"),    2160);
        }
        // If the saved value is no longer in the list (e.g. user just
        // turned presentation OFF while max was 2160), fall back to 1080.
        int idx = resCombo->findData(currentSaved);
        if (idx < 0 && !presentationMode && currentSaved > 1080) {
            QSettings vs("TalQ", "TalQ");
            vs.beginGroup("Video");
            vs.setValue("maxSendHeight", 1080);
            vs.endGroup();
            idx = resCombo->findData(1080);
        }
        resCombo->setCurrentIndex(idx >= 0 ? idx : 0);
        resCombo->blockSignals(false);
    };

    bool presentationMode;
    int  savedRes;
    {
        QSettings vs("TalQ", "TalQ");
        vs.beginGroup("Video");
        presentationMode = vs.value("presentationMode", false).toBool();
        savedRes         = vs.value("maxSendHeight",    720).toInt();
        vs.endGroup();
    }
    presentationCheck->setChecked(presentationMode);
    repopulateRes(presentationMode, savedRes);

    connect(presentationCheck, &QCheckBox::toggled, this,
            [presentationCheck, resCombo, repopulateRes]() {
                const bool on = presentationCheck->isChecked();
                QSettings vs("TalQ", "TalQ");
                vs.beginGroup("Video");
                vs.setValue("presentationMode", on);
                const int cur = vs.value("maxSendHeight", 720).toInt();
                vs.endGroup();
                repopulateRes(on, cur);
            });
    connect(resCombo, QOverload<int>::of(&QComboBox::activated),
            this, [resCombo]() {
                QSettings vs("TalQ", "TalQ");
                vs.beginGroup("Video");
                vs.setValue("maxSendHeight",
                             resCombo->currentData().toInt());
                vs.endGroup();
            });
    share->add(tr("Presentation mode"), tr("Allows 2K and 4K, for slides and small text. Leave it off for ordinary calls."), presentationCheck, tr("2K 4K resolution"));
    share->add(tr("Largest size to send"), tr("For your camera and your screen, from the next call on. TalQ sends less when the connection is slow."), resCombo, tr("resolution 720p 1080p maximum"));

    share->startMore();

    // 0.61.0 — weak-tier HD opt-in. Only affects machines classified below
    // Capable (they send ONE stream: 360p normally, 480p when this is on).
    // Greyed on a Capable machine (its resolution is governed by the combo above).
    auto *weakHdCheck = new Switch;
    {
        QSettings vs("TalQ", "TalQ");
        vs.beginGroup("Video");
        weakHdCheck->setChecked(vs.value("weakHdEnable", false).toBool());
        const int lastCls = vs.value("lastGpuClass", int(talq::GpuClass::Capable)).toInt();
        vs.endGroup();
        const bool isCapable = (lastCls == int(talq::GpuClass::Capable));
        weakHdCheck->setEnabled(!isCapable);
        weakHdCheck->setToolTip(isCapable
            ? tr("This device sends full-quality video; the HD option applies only to "
                 "low-power devices that fall back to a single stream.")
            : tr("Send 480p instead of 360p as this device's single video stream. "
                 "Uses more CPU."));
    }
    connect(weakHdCheck, &QCheckBox::toggled, this, [](bool on) {
        QSettings vs("TalQ", "TalQ");
        vs.beginGroup("Video");
        vs.setValue("weakHdEnable", on);
        vs.endGroup();
    });
    share->add(tr("Better picture from a weak computer"), tr("Sends 480p instead of 360p. Changes nothing on a computer that already sends full quality."), weakHdCheck, tr("HD 480p"));

    // GPU performance override. The device-capability caps (camera 480p + capped
    // screen share on weak iGPUs, to stop the screen-share overload freeze)
    // auto-classify the GPU from its model name + hardware encoder. This lets a
    // user override a wrong guess: "Always full quality" lifts the caps (native
    // screen share + uncapped camera) on a capable GPU TalQ didn't recognise;
    // "Always protected" forces the caps. Stored at Video/gpuClassOverride
    // (0 Auto / 1 AlwaysFull / 2 AlwaysProtected), read in CallManager at startup.
    auto *gpuPerfCombo = new Combo;
    gpuPerfCombo->addItem(tr("Automatic"),           0);
    gpuPerfCombo->addItem(tr("Always full quality"),          1);
    gpuPerfCombo->addItem(tr("Always save power"), 2);
    {
        QSettings vs("TalQ", "TalQ");
        vs.beginGroup("Video");
        const int cur = vs.value("gpuClassOverride", 0).toInt();
        vs.endGroup();
        const int gi = gpuPerfCombo->findData(cur);
        gpuPerfCombo->setCurrentIndex(gi >= 0 ? gi : 0);
    }
    connect(gpuPerfCombo, QOverload<int>::of(&QComboBox::activated),
            this, [gpuPerfCombo]() {
                QSettings vs("TalQ", "TalQ");
                vs.beginGroup("Video");
                vs.setValue("gpuClassOverride", gpuPerfCombo->currentData().toInt());
                vs.endGroup();
            });
    share->add(tr("Graphics performance"), tr("On weak graphics TalQ lowers the video quality so that sharing stays smooth. Change it if TalQ guesses wrong."), gpuPerfCombo, tr("GPU"));

}

// Off, blur or a picture behind you (#20): part of the Camera section.
void SettingsDialog::buildBackground()
{
    Section *camera = page(Page::Camera);

    // ── Background (#20) ──
    // Settings keys mirror upstream Talk (spreed v23.0.4) so a hypothetical
    // cross-config import would round-trip: Talk/Backgrounds/virtualBackground{Enabled,Type,BlurStrength,Url}.

    m_settings.beginGroup("Talk/Backgrounds");
    const bool    bgEnabled   = m_settings.value("virtualBackgroundEnabled", false).toBool();
    const QString bgType      = m_settings.value("virtualBackgroundType", "blur").toString();
    const int     bgStrength  = m_settings.value("virtualBackgroundBlurStrength", 10).toInt();
    const QString bgUrl       = m_settings.value("virtualBackgroundUrl", QString()).toString();
    m_settings.endGroup();

    // Debouncer shared by the slider and Choose… button. 200 ms collapse
    // window — fast enough that a release feels live, slow enough that
    // dragging the slider doesn't churn the publisher pipeline.
    m_bgSettingsDebounce = new QTimer(this);
    m_bgSettingsDebounce->setSingleShot(true);
    m_bgSettingsDebounce->setInterval(200);
    connect(m_bgSettingsDebounce, &QTimer::timeout, this,
            &SettingsDialog::backgroundSettingsChanged);

    m_bgModeCombo = new Combo;
    m_bgModeCombo->addItem(tr("Off"),   QStringLiteral("off"));
    m_bgModeCombo->addItem(tr("Blur"),  QStringLiteral("blur"));
    m_bgModeCombo->addItem(tr("Picture"), QStringLiteral("image"));
    // Disable mouse-wheel scroll on this combo. Default Qt behaviour
    // changes the current item on wheel hover, but our save handler is
    // wired to activated() (click only), so a wheel scroll desyncs the
    // visible item from the saved setting - the user sees "Off" while
    // the engine is still running Blur/Image. Easiest fix: swallow
    // wheel events on the combo with a tiny eventFilter.
    m_bgModeCombo->setFocusPolicy(Qt::StrongFocus);
    m_bgModeCombo->installEventFilter(this);
    {
        const QString cur = bgEnabled ? bgType : QStringLiteral("off");
        int idx = m_bgModeCombo->findData(cur);
        m_bgModeCombo->setCurrentIndex(idx < 0 ? 0 : idx);
    }
    connect(m_bgModeCombo, QOverload<int>::of(&QComboBox::activated), this,
            [this](int) {
        const QString val = m_bgModeCombo->currentData().toString();
        m_settings.beginGroup("Talk/Backgrounds");
        m_settings.setValue("virtualBackgroundEnabled",
                            val != QStringLiteral("off"));
        // Always persist Type so Enabled/Type stay coherent. Off-mode
        // remembers the previously selected mode (defaults to "blur") so
        // an external Enabled toggle re-activates a sane state instead of
        // a stale (possibly-deleted-file) "image" leftover.
        if (val != QStringLiteral("off")) {
            m_settings.setValue("virtualBackgroundType", val);
        } else if (m_settings.value("virtualBackgroundType").toString().isEmpty()) {
            m_settings.setValue("virtualBackgroundType", QStringLiteral("blur"));
        }
        m_settings.endGroup();
        // Mode is a discrete choice — emit immediately, no debounce.
        emit backgroundSettingsChanged();
        emit callBackgroundPicked();   // settings sync (#225): only a nudge
        // Live preview reflects the new mode immediately too.
        syncBgPreview();
    });
    Row *background = camera->add(tr("Background"), tr("Works during a call too."), m_bgModeCombo, tr("virtual blur picture image"));

    // Live preview - shows the user's selected background applied to
    // their own camera in real time, so they can dial in Blur strength
    // or pick an image without having to start a call. With the background
    // off it is the plain camera. The widget is a plain QLabel with a fixed 16:9
    // aspect so the preview pipeline runs at a known size (640x360 →
    // scaled to 320x180 for display).
    m_bgPreviewLabel = new QLabel;
    m_bgPreviewLabel->setFixedSize(320, 180);
    m_bgPreviewLabel->setAlignment(Qt::AlignCenter);
    // Chrome (recessed ground + secondary placeholder text) is theme-driven;
    // styled together with the image grid below via styleBackgroundChrome().
    m_bgPreviewLabel->setWordWrap(true);
    {
        background->below(m_bgPreviewLabel, Qt::AlignLeft);
    }

    m_bgBlurStrengthSlider = new QSlider(Qt::Horizontal);
    m_bgBlurStrengthSlider->setRange(1, 20);
    m_bgBlurStrengthSlider->setValue(qBound(1, bgStrength, 20));
    m_bgBlurStrengthSlider->setTickPosition(QSlider::NoTicks);
    connect(m_bgBlurStrengthSlider, &QSlider::valueChanged, this,
            [this](int v) {
        // Persist eagerly (cheap INI write) but coalesce the signal so
        // CallManager doesn't reconfigure the pipeline 20 times per drag.
        m_settings.beginGroup("Talk/Backgrounds");
        m_settings.setValue("virtualBackgroundBlurStrength", v);
        m_settings.endGroup();
        m_bgSettingsDebounce->start();
        // Slider drag should feel live - the preview engine handles the
        // new strength directly without waiting for the publisher-side
        // debounce.
        if (m_bgPreviewEngine
            && m_bgPreviewEngine->mode() == BackgroundEngine::Mode::Blur) {
            m_bgPreviewEngine->setBlurStrength(v);
        }
    });
    m_blurRow = camera->add(tr("Blur strength"), QString(), m_bgBlurStrengthSlider);
    m_blurRow->setAvailable(bgEnabled && bgType == QLatin1String("blur"));

    // Image picker — 8 bundled thumbnails (from qrc :/bg/backgrounds/) in
    // an IconMode grid + a separate "Choose…" button for user-supplied
    // images. Selection writes the qrc path (or the file path for user
    // images) to virtualBackgroundUrl. Bundled paths start with ":/bg/"
    // so the engine can distinguish them; QImage loads qrc paths natively.
    //
    // The whole image-picker block lives inside m_bgImageSection so it
    // can be hidden when the mode is Off or Blur (where the picker is
    // irrelevant) and only revealed on mode = Image. Reduces visual
    // clutter on the most common path.
    m_bgImageSection = new QWidget;
    auto *imageSectionLayout = new QVBoxLayout(m_bgImageSection);
    imageSectionLayout->setContentsMargins(0, 0, 0, 0);
    imageSectionLayout->setSpacing(8);

    m_bgImageGrid = new QListWidget;
    m_bgImageGrid->setViewMode(QListView::IconMode);
    m_bgImageGrid->setIconSize(QSize(120, 68));
    m_bgImageGrid->setGridSize(QSize(140, 92));
    m_bgImageGrid->setResizeMode(QListView::Adjust);
    m_bgImageGrid->setMovement(QListView::Static);
    m_bgImageGrid->setSelectionMode(QAbstractItemView::SingleSelection);
    m_bgImageGrid->setUniformItemSizes(true);
    m_bgImageGrid->setWrapping(true);
    m_bgImageGrid->setSpacing(8);
    m_bgImageGrid->setMinimumHeight(312);   // three rows: the page scrolls, not the grid in it
    m_bgImageGrid->setFrameShape(QFrame::NoFrame);
    // Make the currently-selected thumbnail visible at a glance: an accent
    // tint + accent-coloured border for the selected item; hovered items
    // get a one-ladder-step lift so it's clear they're clickable. All
    // colours resolve from the active PainterTheme (see
    // styleBackgroundChrome), so the picker retints with the user's theme
    // instead of a fixed teal.
    styleBackgroundChrome(m_bgPreviewLabel, m_bgImageGrid);
    // Re-tint both chrome widgets when the app palette changes (live theme
    // switch). Installed app-wide so this dialog sees ApplicationPaletteChange
    // even while it isn't the active window; handled in eventFilter().
    qApp->installEventFilter(this);

    struct Bundled { const char *label; const char *qrc; };
    static const Bundled kBundled[] = {
        // Labels wrapped with QT_TR_NOOP so lupdate picks them up; the
        // tr() at use site below does the actual translation lookup.
        { QT_TR_NOOP("Office"),        ":/bg/backgrounds/1_office.jpg"        },
        { QT_TR_NOOP("Home"),          ":/bg/backgrounds/2_home.jpg"          },
        { QT_TR_NOOP("Abstract"),      ":/bg/backgrounds/3_abstract.jpg"      },
        { QT_TR_NOOP("Beach"),         ":/bg/backgrounds/4_beach.jpg"         },
        { QT_TR_NOOP("Park"),          ":/bg/backgrounds/5_park.jpg"          },
        { QT_TR_NOOP("Theater"),       ":/bg/backgrounds/6_theater.jpg"       },
        { QT_TR_NOOP("Library"),       ":/bg/backgrounds/7_library.jpg"       },
        { QT_TR_NOOP("Space Station"), ":/bg/backgrounds/8_space_station.jpg" },
    };

    QListWidgetItem *initial = nullptr;

    // Lead with a (None) tile so users can clear an image-mode background
    // without flipping the mode combo to Off. UserRole = empty string;
    // the selection lambda writes empty + the engine returns rgba on
    // empty URL.
    {
        auto *none = new QListWidgetItem(tr("(None)"), m_bgImageGrid);
        none->setData(Qt::UserRole, QString());
        if (bgUrl.isEmpty()) initial = none;
    }

    for (int i = 0; i < int(sizeof(kBundled) / sizeof(kBundled[0])); ++i) {
        const Bundled &b = kBundled[i];
        auto *item = new QListWidgetItem(tr(b.label), m_bgImageGrid);   // its picture: loadBackgroundPictures()
        item->setData(Qt::UserRole, QString::fromLatin1(b.qrc));
        if (bgUrl == QString::fromLatin1(b.qrc)) initial = item;
    }
    if (initial) m_bgImageGrid->setCurrentItem(initial);

    connect(m_bgImageGrid, &QListWidget::itemSelectionChanged, this, [this]() {
        auto *item = m_bgImageGrid->currentItem();
        if (!item) return;
        const QString path = item->data(Qt::UserRole).toString();
        m_settings.beginGroup("Talk/Backgrounds");
        m_settings.setValue("virtualBackgroundUrl", path);
        m_settings.endGroup();
        emit backgroundSettingsChanged();
        emit callBackgroundPicked();   // settings sync (#225): only a nudge
        // Preview's image-mode engine reads the new path immediately so
        // selecting a different bundled background updates the live view.
        if (m_bgPreviewEngine
            && m_bgPreviewEngine->mode() == BackgroundEngine::Mode::Image) {
            m_bgPreviewEngine->setImagePath(path);
        }
    });

    imageSectionLayout->addWidget(m_bgImageGrid);

    // Browse… for user-supplied images. Sits below the grid; picking a
    // file clears the grid selection (we don't try to match user files
    // against the bundled set).
    auto *browseRow = new QHBoxLayout;
    browseRow->setContentsMargins(0, 0, 0, 0);
    m_bgImagePathLabel = new QLabel(bgUrl.isEmpty() || bgUrl.startsWith(QStringLiteral(":/"))
        ? tr("(none — pick a bundled background above, or browse for your own)")
        : QFileInfo(bgUrl).fileName());
    m_bgImagePathLabel->setProperty("role", "rowDesc");
    auto *browseBtn = new QPushButton(tr("Choose your own…"));
    browseBtn->setProperty("variant", "default");
    // Restore previously chosen custom images so they survive a TalQ
    // restart. Stored as a deduped string list under
    // Talk/Backgrounds/customImages; bundled qrc thumbs are NEVER in
    // that list. Missing files (user moved or deleted them) are
    // silently skipped on load.
    auto appendCustomThumb = [this](const QString &path) -> QListWidgetItem * {
        if (path.isEmpty() || path.startsWith(QStringLiteral(":/")))
            return nullptr;
        if (!QFileInfo::exists(path)) return nullptr;
        for (int i = 0; i < m_bgImageGrid->count(); ++i) {
            auto *it = m_bgImageGrid->item(i);
            if (it->data(Qt::UserRole).toString() == path)
                return it;
        }
        QImage img(path);
        if (img.isNull()) return nullptr;
        QPixmap pm = QPixmap::fromImage(img.scaled(120, 68,
            Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation));
        auto *item = new QListWidgetItem(QIcon(pm),
            QFileInfo(path).completeBaseName(), m_bgImageGrid);
        item->setData(Qt::UserRole, path);
        // Tag custom items so the context-menu remove only fires on
        // user-supplied paths; bundled qrc thumbs are immutable.
        item->setData(Qt::UserRole + 1, true);
        return item;
    };
    {
        m_settings.beginGroup("Talk/Backgrounds");
        const QStringList custom = m_settings.value("customImages")
                                       .toStringList();
        m_settings.endGroup();
        for (const QString &p : custom) {
            if (auto *it = appendCustomThumb(p);
                it && p == bgUrl) m_bgImageGrid->setCurrentItem(it);
        }
    }

    connect(browseBtn, &QPushButton::clicked, this,
            [this, appendCustomThumb]() {
        const QString path = QFileDialog::getOpenFileName(this,
            tr("Choose background image"),
            QStandardPaths::writableLocation(QStandardPaths::PicturesLocation),
            tr("Images (*.png *.jpg *.jpeg *.webp *.bmp *.gif);;All files (*)"));
        if (path.isEmpty()) return;
        m_settings.beginGroup("Talk/Backgrounds");
        m_settings.setValue("virtualBackgroundUrl", path);
        QStringList custom = m_settings.value("customImages").toStringList();
        if (!custom.contains(path)) {
            custom.append(path);
            m_settings.setValue("customImages", custom);
        }
        m_settings.endGroup();
        m_bgImagePathLabel->setText(QFileInfo(path).fileName());
        if (auto *it = appendCustomThumb(path)) {
            m_bgImageGrid->setCurrentItem(it);
        }
        emit backgroundSettingsChanged();
        emit callBackgroundPicked();   // settings sync (#225): only a nudge
    });

    // Right-click on a custom thumb opens a small remove menu. Bundled
    // thumbs are immutable - the menu only opens for user-supplied
    // paths (marked by Qt::UserRole + 1 in appendCustomThumb).
    m_bgImageGrid->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_bgImageGrid, &QListWidget::customContextMenuRequested, this,
            [this](const QPoint &pos) {
        auto *item = m_bgImageGrid->itemAt(pos);
        if (!item) return;
        if (!item->data(Qt::UserRole + 1).toBool()) return;
        const QString path = item->data(Qt::UserRole).toString();
        QMenu menu(this);
        QAction *removeAct = menu.addAction(tr("Remove from grid"));
        QAction *chosen = menu.exec(m_bgImageGrid->mapToGlobal(pos));
        if (chosen != removeAct) return;
        m_settings.beginGroup("Talk/Backgrounds");
        QStringList custom = m_settings.value("customImages").toStringList();
        custom.removeAll(path);
        m_settings.setValue("customImages", custom);
        // If the removed thumb was the active background, fall back
        // to the first bundled image so the engine still has a valid
        // path to render.
        if (m_settings.value("virtualBackgroundUrl").toString() == path) {
            const QString fallback = QStringLiteral(":/bg/backgrounds/1_office.jpg");
            m_settings.setValue("virtualBackgroundUrl", fallback);
            for (int i = 0; i < m_bgImageGrid->count(); ++i) {
                if (m_bgImageGrid->item(i)->data(Qt::UserRole).toString() == fallback) {
                    m_bgImageGrid->setCurrentRow(i);
                    break;
                }
            }
        }
        m_settings.endGroup();
        delete m_bgImageGrid->takeItem(m_bgImageGrid->row(item));
        emit backgroundSettingsChanged();
        // A nudge whatever was removed: the controller ignores it unless the stored value moved
        // (removing the picture in use falls back to Office).
        emit callBackgroundPicked();
    });
    browseRow->addWidget(m_bgImagePathLabel, 1);
    browseRow->addWidget(browseBtn, 0);
    imageSectionLayout->addLayout(browseRow);

    // Add the whole image-picker block to the outer tab layout. It's
    // shown/hidden by syncBgPreview based on the current BG mode.
    background->below(m_bgImageSection);
    m_bgImageSection->setVisible(bgEnabled
                                  && bgType == QLatin1String("image"));

}

bool SettingsDialog::eventFilter(QObject *obj, QEvent *event)
{
    // Live theme switch: re-tint the Background tab's hand-styled chrome
    // (preview placeholder + image grid) from the new PainterTheme. The
    // filter is installed on qApp, so gate on obj==this to fire exactly
    // once per palette change. ApplicationPaletteChange (NOT PaletteChange)
    // — the latter recurses via setStyleSheet.
    if (obj == this && event->type() == QEvent::ApplicationPaletteChange)
        styleBackgroundChrome(m_bgPreviewLabel, m_bgImageGrid), restyle(), showPages();
    // The narrow list of sections opens for the search and closes after it.
    if (obj == m_find && (event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut))
        QTimer::singleShot(0, this, &SettingsDialog::layoutNav);
    // Block wheel-scroll on ANY combo box in the dialog. Wheel-while-
    // hovering used to change a combo's selection without firing
    // activated(), so handlers that save on activated only (most of
    // ours) would silently desync the visible from the saved value.
    if (event->type() == QEvent::Wheel && qobject_cast<QComboBox *>(obj))
        return true;
    return QDialog::eventFilter(obj, event);
}

// Enter belongs to the control that has the keyboard. Left to the dialog it would press its first button:
// the Appearance entry, in the middle of a search.
void SettingsDialog::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        event->accept();
        return;
    }
    // Typing with no field to type in is a search.
    const QString text = event->text();
    if (!text.isEmpty() && text.at(0).isLetterOrNumber()
        && !(event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
        m_find->show();
        m_find->setFocus();
        m_find->insert(text);
        event->accept();
        return;
    }
    QDialog::keyPressEvent(event);
}

void SettingsDialog::hideEvent(QHideEvent *event)
{
    QDialog::hideEvent(event);
    // Release the camera as soon as the dialog goes away so an outgoing
    // call from the main window can claim it without contention.
    if (m_bgPreviewSource) m_bgPreviewSource->stop();
    // Stop the mic test so it doesn't hold the capture device open.
    if (m_micTester) m_micTester->stop();
    m_micTesting = false;
    m_cameraShown = false;
    m_find->clear();   // the next opening shows a section, not an old search
    m_settings.setValue(QStringLiteral("WindowGeometry/settingsSize"), size());
}

void SettingsDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    restyle();   // Windows forgets the title bar's colours between two openings
    if (m_find->isHidden()) m_scroll->setFocus();   // icons only: no frame around the first of them
    // The mic-test capture pipeline and (with a virtual background on) the camera
    // preview each open a hardware device — wasapi2src/mfvideosrc init blocks the
    // calling thread for ~100-200 ms. showEvent() runs BEFORE the dialog's first
    // paint, and a singleShot(0) posted here still runs before Qt's deferred
    // paint — either way the paint is starved and the window shows blank-white
    // until the device opens. Instead flag it and let paintEvent() open the
    // devices once the content is actually on screen. The 200 ms fallback timer
    // covers the (unlikely) case where the parent paintEvent is fully occluded by
    // an opaque child and never fires — content is up by then regardless.
    m_deferredDeviceStart = true;
    QTimer::singleShot(200, this, [this]() { startDeferredDevices(); });
}

void SettingsDialog::paintEvent(QPaintEvent *event)
{
    QDialog::paintEvent(event);
    startDeferredDevices();          // fires once; no-op after the first paint
}

void SettingsDialog::startDeferredDevices()
{
    if (!m_deferredDeviceStart)
        return;
    m_deferredDeviceStart = false;
    // The dialog content is on screen now. Open the devices on the NEXT event-loop
    // turn (singleShot(0) so we never block inside a paint handler), so the
    // ~100-200 ms wasapi2src/mfvideosrc init happens with the window already fully
    // drawn instead of behind a blank-white surface.
    QTimer::singleShot(0, this, [this]() {
        if (!isVisible()) return;                  // closed again before we ran
        QElapsedTimer t; t.start();
        // The camera and the microphone, when the open section is the one that shows them.
        syncDevices();
        // Always log (one line per Settings-open, negligible) so the
        // Off-path revert can be positively confirmed as fast in the field,
        // not just inferred from the absence of a slow-path warning.
        qInfo() << "SettingsDialog: deferred device open took" << t.elapsed() << "ms";
    });
}

void SettingsDialog::setSharedBackgroundEngine(BackgroundEngine *engine)
{
    // 0.60.2 (FIX 2) — see the header comment. Injected by MainWindow right
    // after construction, i.e. before the first syncBgPreview() can run
    // (showEvent → deferred device start), so the lazy fallback in
    // syncBgPreview never fires in production. Ignore null so a broken
    // caller can't downgrade an already-injected engine.
    if (engine)
        m_bgPreviewEngine = engine;
}

void SettingsDialog::setCallActive(bool active)
{
    if (m_callActive == active)
        return;
    m_callActive = active;
    if (!isVisible())
        return;                              // hidden: hideEvent() already stopped the source
    if (active) {
        // A call just STARTED while open — release the preview's camera hold NOW so
        // the publisher can claim the (exclusive Windows-MF) device immediately.
        syncBgPreview();
        return;
    }
    // A call just ENDED. Do NOT restart the preview synchronously: hangup's teardown
    // releases the publisher's camera ASYNCHRONOUSLY (mfvideosrc→NULL on a GStreamer
    // worker / a detached unref thread, which can park for a beat), and this slot
    // runs INSIDE the same CallManager::stateChanged→teardown stack. Restarting the
    // preview inline would race the still-held device — the preview's mfvideosrc
    // loses and (BgPreviewSource has no bus watch) sticks on "Starting camera
    // preview…" forever. Defer past the async release; re-check state on fire (the
    // user may have closed the dialog or a new call may have started in the gap).
    QTimer::singleShot(1000, this, [this]() {
        if (!m_callActive && isVisible())
            syncBgPreview();
    });
}

void SettingsDialog::syncBgPreview()
{
    if (!m_bgPreviewLabel) return;

    m_settings.beginGroup("Talk/Backgrounds");
    const bool    enabled  = m_settings.value("virtualBackgroundEnabled", false).toBool();
    const QString type     = m_settings.value("virtualBackgroundType",   "blur").toString();
    const int     strength = m_settings.value("virtualBackgroundBlurStrength", 10).toInt();
    const QString imgUrl   = m_settings.value("virtualBackgroundUrl",    QString()).toString();
    m_settings.endGroup();

    // Show the image picker (header + grid + Choose… row) only when
    // mode is Image. Off and Blur don't need it - hiding cuts visual
    // clutter on the most common path.
    if (m_bgImageSection)
        m_bgImageSection->setVisible(enabled && type == QLatin1String("image"));
    if (m_blurRow)
        m_blurRow->setAvailable(enabled && type == QLatin1String("blur"));

    // Off: the plain camera. The engine is left alone (CallManager has set it to None, and frames pass through it as they
    // are): starting it is what once held up the opening of Settings for seconds.
    const bool background = enabled && type != QLatin1String("off");

    // On-mode (Blur / Image). 0.60.2 (2026-07-13 field RCA): the engine is
    // CallManager's, injected via setSharedBackgroundEngine() — ONE engine,
    // ONE ONNX session process-wide. The dialog used to lazy-construct its
    // OWN BackgroundEngine here, so a single mode-combo click built TWO ORT
    // sessions ~1 ms apart (the immediate backgroundSettingsChanged emit at
    // the combo handler kicked CallManager's engine, then this very slot
    // constructed + kicked the preview's). Sharing is safe: processFrame()
    // serialises all callers on the engine's worker thread, the preview
    // never runs during a call (m_callActive gate below), and both sides
    // apply the same persisted Talk/Backgrounds values so the shared mode/
    // strength/path state cannot diverge. The fallback construction below
    // is defensive only (a dialog used standalone, e.g. in a harness) —
    // production always injects before the first syncBgPreview().
    if (background && !m_bgPreviewEngine) {
        qWarning() << "SettingsDialog: no shared BackgroundEngine injected —"
                      " constructing a private preview engine (fallback)";
        m_bgPreviewEngine = new BackgroundEngine(this);
    }
    if (background && type == QLatin1String("image")) {
        m_bgPreviewEngine->setImagePath(imgUrl);
        m_bgPreviewEngine->setMode(BackgroundEngine::Mode::Image);
    } else if (background) {
        m_bgPreviewEngine->setBlurStrength(strength);
        m_bgPreviewEngine->setMode(BackgroundEngine::Mode::Blur);
    }

    // A live call already holds the (exclusive, on Windows MediaFoundation)
    // camera via the publisher pipeline. Opening a SECOND camera consumer here
    // would STEAL the device from the call — the in-call camera then errors out
    // and can't re-acquire until the call is rebuilt (a field tester, 0.52.16: opened
    // Settings mid-call → camera dead for the rest of the call). So while a call
    // is active we do NOT open the camera for the preview. The chosen background
    // still applies live to the call via backgroundSettingsChanged(); only this
    // settings-side preview pauses.
    if (!m_cameraShown) {
        if (m_bgPreviewSource)
            m_bgPreviewSource->stop();   // another section is open
        return;
    }
    if (m_callActive) {
        if (m_bgPreviewSource)
            m_bgPreviewSource->stop();
        m_bgPreviewLabel->setText(
            tr("Live preview pauses during a call — your camera is in use.\n"
               "Your background still applies to the call."));
        return;
    }
    if (m_deviceManager->videoInputs().isEmpty()) {
        if (m_bgPreviewSource)
            m_bgPreviewSource->stop();
        m_bgPreviewLabel->setText(tr("No camera found"));
        return;
    }

    if (!m_bgPreviewSource) {
        m_bgPreviewSource = new BgPreviewSource(m_bgPreviewEngine, this);
        connect(m_bgPreviewSource, &BgPreviewSource::imageReady, this,
                [this](const QImage &img) {
            if (!m_bgPreviewLabel || !m_bgPreviewSource->isRunning()) return;   // one on its way after a stop
            m_bgPreviewLabel->setPixmap(QPixmap::fromImage(img).scaled(
                m_bgPreviewLabel->size(),
                Qt::KeepAspectRatio, Qt::SmoothTransformation));
        });
        connect(m_bgPreviewSource, &BgPreviewSource::unavailable, this,
                [this](const QString &reason) {
            if (!m_bgPreviewLabel) return;
            m_bgPreviewLabel->setPixmap(QPixmap());
            m_bgPreviewLabel->setText(
                tr("Live preview unavailable: %1").arg(reason));
        });
    }

    const int device = qMax(0, m_deviceManager->selectedVideoInput());   // as CallManager::videoDeviceIndex()
    const bool opens = !m_bgPreviewSource->isRunning() || device != m_previewDevice;
    m_previewDevice = device;
    if (!opens) return;
    m_bgPreviewLabel->setText(tr("Starting camera preview…"));
    QElapsedTimer t;
    t.start();
    m_bgPreviewSource->setDevice(device);
    m_bgPreviewSource->start();
    qInfo() << "SettingsDialog: camera preview opened in" << t.elapsed() << "ms, camera" << device;
    // A camera another app holds gives neither a picture nor an error. (A first blurred picture can take 6 s.)
    QTimer::singleShot(10000, m_bgPreviewSource, [this, device]() {
        if (m_bgPreviewSource->isRunning() && device == m_previewDevice && m_bgPreviewLabel->pixmap().isNull())
            m_bgPreviewLabel->setText(tr("No picture from the camera. Another app may be using it."));
    });
}

void SettingsDialog::buildNotifications()
{
    Section *notif = page(Page::Notifications);

    m_notifEnabled = new Switch;
    connect(m_notifEnabled, &QCheckBox::toggled, this, [this](bool checked) {
        m_notifications->setNotificationsEnabled(checked);  // also persists (its only writer)
    });
    notif->add(tr("Desktop notifications"), tr("A pop-up when a new message arrives. To silence one chat, right-click it in the list."), m_notifEnabled, tr("popup toast mute"));

    // Off by default: a chat set to Never (right-click it > Notifications) adds nothing
    // to the unread numbers -- its own badge, a folder's total, the tray and taskbar
    // count. Switch it on to keep counting them. The model recounts at once.
    m_countMuted = new Switch;
    connect(m_countMuted, &QCheckBox::toggled, this, [this](bool checked) {
        m_notifications->setCountMutedChats(checked);  // also persists (its only writer)
    });
    

    m_styleCombo = new Combo;
    m_styleCombo->addItem(tr("TalQ's own pop-ups"), QStringLiteral("popup"));
    m_styleCombo->addItem(tr("Windows notifications"), QStringLiteral("windows"));
    connect(m_styleCombo, QOverload<int>::of(&QComboBox::activated), this, [this](int) {
        const QString style = m_styleCombo->currentData().toString();
        m_notifications->setNotifStyle(style);
        m_settings.beginGroup("Notifications");
        m_settings.setValue("style", style);
        m_settings.endGroup();
    });
    notif->add(tr("Look of the pop-ups"), QString(), m_styleCombo, tr("style toast"));
    notif->add(tr("Count muted chats and topics"),
               tr("Adds their unread messages to every number. Off, a muted chat shows none and a muted topic a grey one."),
               m_countMuted, tr("unread badge"));

    notif->heading(tr("Sounds"));

    // The Direct sound (the message sound that existed before #187) — one combo
    // for None / System default / each bundled tone. Roster comes from
    // NotificationManager::bundledTones() so the Settings list and the tray
    // submenu can never drift apart. Picking a real tone auditions it once.
    m_soundCombo = new Combo;
    m_soundCombo->addItem(tr("None"),           QStringLiteral("none"));
    m_soundCombo->addItem(tr("System default"), QStringLiteral("system"));
    for (const auto &t : NotificationManager::bundledTones())
        m_soundCombo->addItem(t.second, t.first);
    connect(m_soundCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int idx) {
        const QString id = m_soundCombo->itemData(idx).toString();
        m_notifications->setSoundId(id);
        m_settings.beginGroup("Notifications");
        m_settings.setValue("soundId", id);
        m_settings.endGroup();
        if (id != "none" && id != "system")
            m_notifications->playCurrentSound();  // audition
    });
    notif->add(tr("Direct messages and mentions"), QString(), m_soundCombo, tr("sound tone"));

    // The Group sound (#187). Its first item is what an unset sound means, so nothing changes for
    // anyone until they pick here. The combo is its only writer.
    m_groupSoundCombo = new Combo;
    m_groupSoundCombo->addItem(tr("Same as direct messages"),
                               QString::fromLatin1(talq::chatsound::kGroupSoundSame));
    m_groupSoundCombo->addItem(tr("None"),           QStringLiteral("none"));
    m_groupSoundCombo->addItem(tr("System default"), QStringLiteral("system"));
    for (const auto &t : NotificationManager::bundledTones())
        m_groupSoundCombo->addItem(t.second, t.first);
    connect(m_groupSoundCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int idx) {
        const QString id = m_groupSoundCombo->itemData(idx).toString();
        m_notifications->setGroupSoundId(id);
        m_notifications->playSound(id);   // audition: a tone only, quiet for the rest
    });
    notif->add(tr("Group messages"), QString(), m_groupSoundCombo, tr("sound tone"));

    // Incoming-call ringtone — loops while a call is ringing. Roster from
    // CallManager::ringtones(); picking a tone auditions it once.
    m_ringtoneCombo = new Combo;
    for (const auto &r : CallManager::ringtones())
        m_ringtoneCombo->addItem(r.second, r.first);
    connect(m_ringtoneCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int idx) {
        const QString id = m_ringtoneCombo->itemData(idx).toString();
        m_settings.beginGroup("Calls");
        m_settings.setValue("incomingRingtone", id);
        m_settings.endGroup();
        emit incomingRingtoneChanged(id);   // settings sync: a local change
        if (id != "none")
            CallManager::auditionRingtone(id);  // brief one-shot preview
    });
    notif->add(tr("Call ringtone"), tr("When someone calls you."), m_ringtoneCombo, tr("sound ring"));

    // Outgoing-call (calling…) tone — separate from the incoming ringtone, since
    // some of the bundled tones suit the calling side better. "Ringback tone"
    // (default) is the classic brrr-brrr; the rest mirror the ringtone roster.
    m_outgoingRingtoneCombo = new Combo;
    m_outgoingRingtoneCombo->addItem(tr("Ringback tone"), QStringLiteral("ringback"));
    for (const auto &r : CallManager::ringtones())
        m_outgoingRingtoneCombo->addItem(r.second, r.first);
    connect(m_outgoingRingtoneCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int idx) {
        const QString id = m_outgoingRingtoneCombo->itemData(idx).toString();
        m_settings.beginGroup("Calls");
        m_settings.setValue("outgoingRingtone", id);
        m_settings.endGroup();
        if (id != "none")
            CallManager::auditionRingtone(id);  // brief one-shot preview
    });
    notif->add(tr("Outgoing call sound"), tr("While you are calling someone."), m_outgoingRingtoneCombo, tr("ringback tone"));

}

void SettingsDialog::buildAppearance()
{
    Section *look = page(Page::Appearance);

    m_themeCombo = new QComboBox(this);
    m_themeCombo->hide();   // the cards stand in for it
    const PainterTheme::Theme kThemes[] = {
        PainterTheme::Theme::Ember, PainterTheme::Theme::Warm,
        PainterTheme::Theme::Vivid, PainterTheme::Theme::Paper
    };
    for (auto th : kThemes)
        m_themeCombo->addItem(PainterTheme::themeLabel(th), PainterTheme::themeId(th));
    m_settings.beginGroup("Theme");
    QString curThemeId = m_settings.value("theme",
        PainterTheme::themeId(PainterTheme::Theme::Vivid)).toString();
    m_settings.endGroup();
    {
        int idx = m_themeCombo->findData(curThemeId);
        m_themeCombo->setCurrentIndex(idx < 0 ? 2 : idx);  // 2 == Vivid (default)
    }
    connect(m_themeCombo, &QComboBox::currentIndexChanged, this, [this](int) {
        PainterTheme::Theme th = PainterTheme::themeFromId(
            m_themeCombo->currentData().toString(), PainterTheme::Theme::Vivid);
        emit themeIdChanged(static_cast<int>(th));
        // The chat-background previews are drawn in the theme's colours: redraw them now.
        if (m_chatPatternCombo) {
            const PainterTheme pt(th);
            for (int i = 0; i < m_chatPatternCombo->count(); ++i) {
                const ChatPattern::Kind k = ChatPattern::fromId(m_chatPatternCombo->itemData(i).toString());
                m_chatPatternCombo->setItemIcon(i, QIcon(chatPatternSwatch(
                    k, pt, m_chatPatternCombo->iconSize(), devicePixelRatioF())));
            }
        }
    });
    m_themeCards = new ThemeCards(m_themeCombo);
    look->add(tr("Theme"), tr("Ctrl+D switches to the next one."), nullptr, tr("dark light colours Ember Warm Vivid Paper"))
        ->below(m_themeCards);

    // Interface size: the whole window, its text, icons and cards together,
    // applied at once (talq::zoom). Ctrl+= and Ctrl+- move through the same steps.
    {
        m_interfaceScaleCombo = new Combo();
        for (double z : talq::zoom::kSteps)
            m_interfaceScaleCombo->addItem(QStringLiteral("%1 %").arg(qRound(z * 100)), z);
        m_interfaceScaleCombo->setCurrentIndex(talq::zoom::nearestStep(talq::zoom::stored()));
        connect(m_interfaceScaleCombo, &QComboBox::currentIndexChanged, this, [this](int) {
            const double z = m_interfaceScaleCombo->currentData().toDouble();
            talq::zoom::store(z);
            emit interfaceScaleChanged(z);
        });
        look->add(tr("Interface size"), tr("Text, icons and cards together. Ctrl+= and Ctrl+-, and Ctrl+0 for 100 %."), m_interfaceScaleCombo, tr("zoom font larger smaller"));
    }

    // Chat background: the faint pattern behind the messages. Saved here and
    // announced; MainWindow hands it to the chat view.
    m_chatPatternCombo = new Combo();
    m_chatPatternCombo->setIconSize(QSize(42, 30));
    {
        const PainterTheme th = activeTheme();
        for (ChatPattern::Kind k : ChatPattern::all()) {
            m_chatPatternCombo->addItem(
                QIcon(chatPatternSwatch(k, th, m_chatPatternCombo->iconSize(), devicePixelRatioF())),
                ChatPattern::label(k), ChatPattern::id(k));
            m_chatPatternCombo->setItemData(m_chatPatternCombo->count() - 1,
                                            ChatPattern::description(k), Qt::ToolTipRole);
        }
        const QString cur = ChatPattern::id(ChatPattern::fromId(
            m_settings.value(ChatPattern::settingsKey()).toString()));
        m_chatPatternCombo->setCurrentIndex(qMax(0, m_chatPatternCombo->findData(cur)));
    }
    connect(m_chatPatternCombo, &QComboBox::currentIndexChanged, this, [this](int) {
        const QString id = m_chatPatternCombo->currentData().toString();
        m_settings.setValue(ChatPattern::settingsKey(), id);
        emit chatPatternChanged(id);
    });
    look->add(tr("Chat background"), tr("A faint pattern behind the messages."), m_chatPatternCombo, tr("wallpaper pattern"));

    m_chatListCombo = new Combo;
    using talq::topicview::ListMode;
    m_chatListCombo->addItem(tr("Names and last messages"), talq::topicview::id(ListMode::Full));
    m_chatListCombo->addItem(tr("Icons when topics are open"), talq::topicview::id(ListMode::WithTopics));
    m_chatListCombo->addItem(tr("Icons and counters only"), talq::topicview::id(ListMode::Icons));
    connect(m_chatListCombo, &QComboBox::currentIndexChanged, this, [this](int) {
        m_settings.setValue(talq::topicview::listModeKey(), m_chatListCombo->currentData().toString());
        m_settings.remove(QStringLiteral("Sidebar/pinnedFromTopics"));
        emit chatListModeChanged();
    });
    look->add(tr("Chat list"), tr("Icons leave more room for the messages. Ctrl+Shift+L switches by hand."), m_chatListCombo, tr("sidebar narrow"));

    m_topicViewCombo = new Combo;
    m_topicViewCombo->addItem(tr("Beside the chat list"), talq::topicview::id(talq::topicview::View::Column));
    m_topicViewCombo->addItem(tr("In a bar above the messages"), talq::topicview::id(talq::topicview::View::Bar));
    m_topicViewCombo->addItem(tr("Under the chat in the chat list"), talq::topicview::id(talq::topicview::View::List));
    connect(m_topicViewCombo, &QComboBox::currentIndexChanged, this, [this](int) {
        m_settings.setValue(talq::topicview::defaultKey(), m_topicViewCombo->currentData().toString());
        emit topicViewChanged();
    });
    look->add(tr("Topics of a chat"), tr("For one chat: the \u22EF above its topics, or a right click on \u201CMain chat\u201D under it. In a narrow window a column becomes the bar."), m_topicViewCombo, tr("threads"));

    m_accountViewCombo = new Combo;
    m_accountViewCombo->addItem(tr("A column on the left"), talq::accounts::id(talq::accounts::View::Column));
    m_accountViewCombo->addItem(tr("A menu on your picture"), talq::accounts::id(talq::accounts::View::Menu));
    m_accountViewCombo->addItem(tr("All chats in one list"), talq::accounts::id(talq::accounts::View::List));
    connect(m_accountViewCombo, &QComboBox::currentIndexChanged, this, [this](int) {
        m_settings.setValue(talq::accounts::viewKey(), m_accountViewCombo->currentData().toString());
        emit accountViewChanged();
    });
    m_accountViewRow = look->add(tr("Accounts"), tr("Where you change from one account to another. In a narrow window the column becomes the menu."), m_accountViewCombo, tr("servers switch multi"));

    m_linkPreviews = new Switch;
    connect(m_linkPreviews, &QCheckBox::toggled, this, [this](bool checked) {
        m_settings.beginGroup("General");
        m_settings.setValue("linkPreviews", checked);
        m_settings.endGroup();
        emit linkPreviewsChanged(checked);
    });
    look->add(tr("Link previews"), tr("A title and a picture under a link someone posts. Your own server fetches them, "
              "so the site never sees your address."), m_linkPreviews, tr("url website"));
}

void SettingsDialog::buildStartClose()
{
    Section *start = page(Page::StartClose);

    m_autoStart = new Switch;
    connect(m_autoStart, &QCheckBox::toggled, this, [this](bool checked) {
        m_appSettings->setAutoStart(checked);
        m_settings.beginGroup("General");
        m_settings.setValue("autoStart", checked);
        m_settings.endGroup();
    });
    start->add(tr("Start with Windows"), QString(), m_autoStart, tr("autostart startup boot"));

    m_startMinimized = new Switch;
    connect(m_startMinimized, &QCheckBox::toggled, this, [this](bool checked) {
        m_settings.beginGroup("General");
        m_settings.setValue("startMinimized", checked);
        m_settings.endGroup();
    });
    start->add(tr("Start minimized to the tray"), QString(), m_startMinimized, tr("hidden"));

    m_closeBehaviorCombo = new Combo;
    {
        using CloseBehavior::Mode;
        const struct { Mode mode; QString label, tip; } choices[] = {
            { Mode::MinimizeToTaskbar, tr("Minimize to the taskbar"),
              tr("TalQ stays on the taskbar, with your unread count on its button.") },
            { Mode::MinimizeToTray, tr("Minimize to the tray"),
              tr("TalQ leaves the taskbar and Alt+Tab; its icon next to the clock "
                 "shows your unread count and brings it back.") },
            { Mode::Quit, tr("Quit"), tr("TalQ closes.") },
        };
        for (const auto &c : choices) {
            m_closeBehaviorCombo->addItem(c.label, CloseBehavior::id(c.mode));
            m_closeBehaviorCombo->setItemData(m_closeBehaviorCombo->count() - 1, c.tip,
                                              Qt::ToolTipRole);
        }
    }
    connect(m_closeBehaviorCombo, &QComboBox::currentIndexChanged, this, [this](int) {
        const QString id = m_closeBehaviorCombo->currentData().toString();
        m_settings.beginGroup("General");
        m_settings.setValue(CloseBehavior::settingsKey(), id);
        m_settings.endGroup();
        emit closeBehaviorChanged(CloseBehavior::fromStored(id));
    });
    start->add(tr("When closing the window"), tr("What the X does. In the tray, TalQ keeps running and notifying you."), m_closeBehaviorCombo, tr("exit quit minimize tray"));
}


void SettingsDialog::buildSync()
{
    Section *sync = page(Page::Sync);

    // Folder sync (spec D24). The row only REPORTS the switch: nothing here reads
    // or writes QSettings and the dialog has no pointer to the sync controller.
    // MainWindow pushes what to show through setFolderSyncUi() on every open and on
    // every state change, and answers folderSyncToggled / folderSyncNowRequested.

    // The control has no text of its own (makeSettingRow() puts the name in a label
    // beside it), so the accessible name is set here or a screen reader would
    // announce an unnamed check box.
    m_folderSync = new Switch;
    m_folderSync->setAccessibleName(tr("Keep my folders in sync"));
    connect(m_folderSync, &QCheckBox::toggled, this, &SettingsDialog::folderSyncToggled);
    Row *folders = sync->add(tr("Keep my folders in sync"),
        tr("The same folders on every device you turn this on for. They are kept in one small file in your own Nextcloud."),
        m_folderSync, tr("synchronise"));
    folders->details(tr("What exactly is saved?"), tr("Keep your folders the same on every computer you turn this on for, "
           "on this account: their names, order, which chats are in them (by "
           "room code; no chat names or messages) and whether they are open. "
           "They are saved in one small hidden file, .talq-folders.json, in "
           "your own Nextcloud Files, and nothing else (the first time sync "
           "starts on a computer, it makes a tiny test file and normally "
           "deletes it right away). While this is off, nothing leaves this computer. Turning it "
           "off stops syncing and leaves the file in place; after turning sync "
           "off on every computer, you can delete it in Files. A folder deleted "
           "on one computer is deleted on the others."));

    // Under the row, as separate widgets (makeSettingRow() has no slot for them).
    // Same look as the description above it: role "settingDesc" is the theme's
    // small secondary text, so no colour is set here.
    m_folderSyncStatus = new QLabel;
    m_folderSyncStatus->setProperty("role", "rowDesc");
    m_folderSyncStatus->setWordWrap(true);
    // Plain text, always: the line is produced elsewhere (MainWindow, from the sync
    // controller's facts), so it is never given the chance to be read as markup.
    m_folderSyncStatus->setTextFormat(Qt::PlainText);
    folders->below(m_folderSyncStatus);

    m_folderSyncNow = new QPushButton(tr("Sync now"));
    m_folderSyncNow->setProperty("variant", "default");
    m_folderSyncNow->setCursor(Qt::PointingHandCursor);
    connect(m_folderSyncNow, &QPushButton::clicked, this, &SettingsDialog::folderSyncNowRequested);
    folders->below(m_folderSyncNow, Qt::AlignLeft);

    // Until MainWindow pushes the real state: switch off and disabled, no status,
    // no button. Nothing can be turned on from a row nobody is listening to.
    setFolderSyncUi(FolderSyncUi{});

    // Settings sync (#67), directly under the folder row and on the same terms: the row only REPORTS
    // the switch; MainWindow writes the key, drives the controller and pushes what to show.
    m_settingsSync = new Switch;
    m_settingsSync->setAccessibleName(tr("Keep my settings in sync"));
    connect(m_settingsSync, &QCheckBox::toggled, this, &SettingsDialog::settingsSyncToggled);
    Row *settings = sync->add(tr("Keep my settings in sync"),
        tr("Theme, chat background, chat list, topics, sounds, call background and the stickers you added, the same on all your devices."),
        m_settingsSync, tr("synchronise"));

    m_settingsSyncStatus = new QLabel;
    m_settingsSyncStatus->setProperty("role", "rowDesc");
    m_settingsSyncStatus->setWordWrap(true);
    m_settingsSyncStatus->setTextFormat(Qt::PlainText);   // produced elsewhere: never read as markup
    settings->below(m_settingsSyncStatus);

    m_settingsSyncNow = new QPushButton(tr("Sync now"));
    m_settingsSyncNow->setProperty("variant", "default");
    m_settingsSyncNow->setCursor(Qt::PointingHandCursor);
    connect(m_settingsSyncNow, &QPushButton::clicked, this, &SettingsDialog::settingsSyncNowRequested);
    settings->below(m_settingsSyncNow, Qt::AlignLeft);

    // Until MainWindow pushes the real state: off, disabled, no status, no button.
    setSettingsSyncUi(SettingsSyncUi{});

}

void SettingsDialog::buildHelp()
{
    Section *help = page(Page::Help);

    // Log access — make it easy to send the log when reporting a call/video
    // issue, without hunting through AppData. "Save a copy…" writes the live
    // talq_debug.log somewhere the user picks (defaults to the Desktop);
    // "Open log folder" reveals it in the file manager.
    {
        auto *saveBtn = new QPushButton(tr("Save a copy…"));
        saveBtn->setProperty("variant", "default");
        connect(saveBtn, &QPushButton::clicked, this, [this]() {
            const QString src = TalqLog::g_logPath;
            if (src.isEmpty() || !QFile::exists(src)) {
                QMessageBox::information(this, tr("Save log"),
                    tr("No log file is available yet."));
                return;
            }
            // Default name carries a timestamp so multiple saved logs don't
            // overwrite each other (e.g. talq_debug_20260601_111530.log).
            const QString stamp =
                QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss");
            const QString suggested =
                QStandardPaths::writableLocation(QStandardPaths::DesktopLocation)
                + "/talq_debug_" + stamp + ".log";
            const QString dst = QFileDialog::getSaveFileName(this,
                tr("Save log copy"), suggested, tr("Log files (*.log)"));
            if (dst.isEmpty()) return;   // cancelled
            QFile::remove(dst);          // overwrite if the user picked an existing name
            if (QFile::copy(src, dst)) {
                QMessageBox::information(this, tr("Save log"),
                    tr("Saved a copy of the log to:\n%1").arg(dst));
            } else {
                QMessageBox::warning(this, tr("Save log"),
                    tr("Couldn't save the log copy. The log may be in use; "
                       "try again."));
            }
        });

        auto *openBtn = new QPushButton(tr("Open log folder"));
        openBtn->setProperty("variant", "default");
        connect(openBtn, &QPushButton::clicked, this, [this]() {
            const QString src = TalqLog::g_logPath;
            const QString dir = src.isEmpty()
                ? QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                : QFileInfo(src).absolutePath();
            QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
        });

        auto *logRow = new QWidget;
        auto *logRowLayout = new QHBoxLayout(logRow);
        logRowLayout->setContentsMargins(0, 0, 0, 0);
        logRowLayout->setSpacing(8);
        logRowLayout->addStretch();
        logRowLayout->addWidget(saveBtn);
        logRowLayout->addWidget(openBtn);
        help->add(tr("Log"), tr("To attach to a report about a call or anything else."), logRow, tr("debug diagnostic file"));

        // "Send debug log" (#193), under the log buttons: one status line beside it, empty
        // until there is something to say. Shown only by setDebugLogUi().
        // The user's own words on why go with the file (its caption), so the receivers know what to look for.
        m_debugLogRow = new QWidget;
        auto *sendColumn = new QVBoxLayout(m_debugLogRow);
        sendColumn->setContentsMargins(0, 0, 0, 0);
        sendColumn->setSpacing(6);
        m_debugLogNote = new QLineEdit;
        m_debugLogNote->setPlaceholderText(tr("What went wrong? (optional)"));
        m_debugLogNote->setAccessibleName(tr("What went wrong"));
        m_debugLogNote->setMaxLength(2000);
        m_debugLogNote->setClearButtonEnabled(true);
        sendColumn->addWidget(m_debugLogNote);
        auto *sendRowLayout = new QHBoxLayout;
        sendRowLayout->setContentsMargins(0, 0, 0, 0);
        sendRowLayout->setSpacing(8);
        sendColumn->addLayout(sendRowLayout);
        m_debugLogStatus = new QLabel;
        m_debugLogStatus->setProperty("role", "rowDesc");
        m_debugLogStatus->setTextFormat(Qt::PlainText);   // produced elsewhere: never read as markup
        m_debugLogStatus->setWordWrap(true);
        m_debugLogStatus->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        sendRowLayout->addWidget(m_debugLogStatus, 1);
        m_debugLogSend = new QPushButton(tr("Send debug log"));
        m_debugLogSend->setProperty("variant", "default");
        m_debugLogSend->setCursor(Qt::PointingHandCursor);
        connect(m_debugLogSend, &QPushButton::clicked, this, [this]() {
            m_debugLogSend->setEnabled(false);   // a second click while sending does nothing
            emit sendDebugLogRequested(m_debugLogNote->text());
        });
        // Enter in the note sends, as the button would.
        connect(m_debugLogNote, &QLineEdit::returnPressed, m_debugLogSend, [this]() {
            if (m_debugLogSend->isEnabled()) m_debugLogSend->click();
        });
        sendRowLayout->addWidget(m_debugLogSend);
        m_debugLogHost = help->add(tr("Send the log"), tr("To the people who run TalQ for you."), m_debugLogRow, tr("debug report"));
        setDebugLogUi(DebugLogUi{});
    }

    // One-click full diagnostics: app/OS/GPU/displays/GStreamer/WGC/devices/
    // settings + the recent log, written to a single .txt the user can send.
    // This is what answers "what GPU / Windows build / plugins do they have?"
    // in one shot instead of a remote-debugging back-and-forth.
    {
        auto *diagBtn = new QPushButton(tr("Collect…"));
        diagBtn->setProperty("variant", "default");
        connect(diagBtn, &QPushButton::clicked, this, [this]() {
            QString text =
                QStringLiteral("TalQ diagnostics\n================\nGenerated: ")
                + QDateTime::currentDateTime().toString(Qt::ISODate)
                + QStringLiteral("\n\n[App]\nVersion:  ")
                + QString::fromLatin1(talq::appVersion()) + " \""
                + QString::fromLatin1(talq::codename()) + "\"\n";
            text += QStringLiteral("Build:    ") + QString::fromLatin1(talq::buildStamp()) + "\n";
#ifdef TALQ_PRERELEASE
            text += QStringLiteral("Channel:  PRE-RELEASE build\n");
#else
            text += QStringLiteral("Channel:  stable build\n");
#endif
            if (Organisation *org = Organisation::instance(); org && org->isActive())
                text += QStringLiteral("Organisation: %1 (%2)\n").arg(org->displayName(), org->payload()->id);
            else
                text += QStringLiteral("Brand:    generic\n");
            text += "\n";
            // Every way in to the server (#185): host, last check, which one is active.
            // Only for an account with doors; the file is unchanged for every other.
            if (m_entries) {
                const QStringList ways = m_entries->statusLines();
                if (!ways.isEmpty())
                    text += QStringLiteral("[Ways in to the server]\n") + ways.join(QLatin1Char('\n'))
                            + QStringLiteral("\n\n");
            }
            text += talq::collectSystemDiagnostics();
            text += QStringLiteral("\n[Recent log: talq_debug.log]\n");
            text += talq::tailDebugLog(2 * 1024 * 1024);

            const QString stamp =
                QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss");
            const QString path =
                QStandardPaths::writableLocation(QStandardPaths::DesktopLocation)
                + "/TalQ-diagnostics-" + stamp + ".txt";
            QFile f(path);
            if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
                f.write(text.toUtf8());
                f.close();
                QDesktopServices::openUrl(QUrl::fromLocalFile(path));
                QMessageBox::information(this, tr("Diagnostics"),
                    tr("Saved diagnostics to:\n%1\n\nIt has been opened — send "
                       "this file to the developers when reporting a problem.").arg(path));
            } else {
                QMessageBox::warning(this, tr("Diagnostics"),
                    tr("Couldn't write the diagnostics file."));
            }
        });
        auto *diagRow = new QWidget;
        auto *diagRowLayout = new QHBoxLayout(diagRow);
        diagRowLayout->setContentsMargins(0, 0, 0, 0);
        diagRowLayout->addStretch();
        diagRowLayout->addWidget(diagBtn);
        help->add(tr("Computer details"), tr("System, graphics, devices, plugins and the newest log, in one text file for the developers."), diagRow, tr("diagnostics GPU"));
    }

    help->startMore();
    // Detailed debug logging. Always-on by default — a comms app dying
    // mid-call without a log is the recurring "no evidence" failure. Users
    // who want a smaller log can opt out here; effect on next launch (the
    // flag is read once in main.cpp before Qt is up).
    m_detailedLogging = new Switch;
    m_settings.beginGroup("Diagnostics");
    m_detailedLogging->setChecked(m_settings.value("detailedLogging", true).toBool());
    m_settings.endGroup();
    connect(m_detailedLogging, &QCheckBox::toggled, this, [this](bool on) {
        m_settings.beginGroup("Diagnostics");
        m_settings.setValue("detailedLogging", on);
        m_settings.endGroup();
        // Live-apply for app qDebug. GST_DEBUG level is captured by GStreamer
        // at gst_init time → only a restart flips the GST trace floor.
        TalqLog::g_verbose = on;
    });
    help->add(tr("Detailed log"), tr("Writes more into the log. Best left on: it is what finds the cause of a problem."), m_detailedLogging, tr("debug diagnostics"));

    // Verbose call diagnostics — gates the per-second [MEDIA]/[LEAK] heartbeats
    // CallManager logs during a call (call-health trajectory + cross-thread
    // frame-flow gauges) for tracking down freezes / memory growth in the
    // field. OFF by default (they qInfo every second and force a disk sync).
    // Write-only here; CallManager reads Debug/mediaDiagnostics at the start of
    // each call (and the TALQ_MEDIA_DIAG env var overrides it on dev builds).
    auto *diagCheck = new Switch;
    diagCheck->setChecked(m_settings.value("Debug/mediaDiagnostics", false).toBool());
    connect(diagCheck, &QCheckBox::toggled, this, [this](bool checked) {
        m_settings.setValue("Debug/mediaDiagnostics", checked);
    });
    help->add(tr("Detailed call log"), tr("Every second of a call, to find out why a picture froze. Off unless asked for, from the next call on."),
              diagCheck, tr("verbose diagnostics"));
}

void SettingsDialog::buildUpdates()
{
    Section *updates = page(Page::Updates);

    // Check and install now, instead of waiting for the next look. It does not wait for you to be
    // idle, but never restarts during a call (MainWindow sees to that). The button is its own status
    // line; MainWindow drives the result through setUpdateNowStatus().
    m_updateNowBtn = new QPushButton(tr("Update now"));
    m_updateNowBtn->setCursor(Qt::PointingHandCursor);
    m_updateNowBtn->setProperty("variant", "default");
    connect(m_updateNowBtn, &QPushButton::clicked, this, [this]() {
        m_updateNowBtn->setEnabled(false);
        m_updateNowBtn->setText(tr("Checking for updates…"));
        emit updateNowRequested();
    });
    // Only looks: an update it finds is announced by the banner above the chats, and installed when you say.
    auto *check = new QPushButton(tr("Check"));
    check->setProperty("variant", "default");
    check->setCursor(Qt::PointingHandCursor);
    auto *checked = new QLabel;
    checked->setProperty("role", "rowDesc");
    checked->setWordWrap(true);
    checked->hide();
    connect(check, &QPushButton::clicked, this, [this, check, checked]() {
        check->setEnabled(false);
        checked->setText(tr("Checking…"));
        checked->show();
        emit checkForUpdatesRequested();
        // UpdateChecker has no "finished" signal; the banner shows whatever it finds.
        QTimer::singleShot(3500, this, [check, checked]() {
            check->setEnabled(true);
            checked->setText(tr("Checked just now. Without a banner above your chats, you have the newest version."));
        });
    });
    auto *versionButtons = new QWidget;
    auto *versionLayout = new QHBoxLayout(versionButtons);
    versionLayout->setContentsMargins(0, 0, 0, 0);
    versionLayout->setSpacing(8);
    versionLayout->addWidget(check);
    versionLayout->addWidget(m_updateNowBtn);
    Row *version = updates->add(QStringLiteral("TalQ %1 \u201C%2\u201D").arg(QString::fromLatin1(talq::appVersion()),
                                                                       QString::fromLatin1(talq::codename())),
                                tr("\"Update now\" also installs what it finds. Build %1.").arg(QString::fromLatin1(talq::buildStamp())),
                                versionButtons, tr("version check codename"));
    version->below(checked);
    const QString story = codenameBlurb(QString::fromLatin1(talq::codename()));
    if (!story.isEmpty())
        version->details(tr("About the name"), story);

    m_updatesAutoCheck = new Switch;
    m_updatesAutoCheck->setChecked(
        QSettings().value(QStringLiteral("updates/autoCheck"), true).toBool());
    connect(m_updatesAutoCheck, &QCheckBox::toggled, this, [](bool checked) {
        QSettings().setValue(QStringLiteral("updates/autoCheck"), checked);
    });
    updates->add(tr("Automatic updates"), tr("Looks at the start and every 5 minutes. A banner says when a new version is ready."), m_updatesAutoCheck, tr("check"));

    // 0.40.2 —opt-in auto-install with an idle gate. Defaults: ON, 5 min
    // (matches the auto-away threshold). Hard gates checked at install
    // time: never auto-install during a call, with unsent composer text,
    // or mid-upload — those checks live in MainWindow.
    m_updatesAutoInstall = new Switch;
    m_updatesAutoInstall->setChecked(
        QSettings().value(QStringLiteral("updates/autoInstall"), true).toBool());
    connect(m_updatesAutoInstall, &QCheckBox::toggled, this, [](bool checked) {
        QSettings().setValue(QStringLiteral("updates/autoInstall"), checked);
    });
    updates->add(tr("Install while I am away"), tr("TalQ restarts itself when nobody uses the computer: never in a call or with unsent text."), m_updatesAutoInstall, tr("idle restart"));

    {
        m_updatesIdleWait = new Combo;
        m_updatesIdleWait->addItem(tr("1 minute"),  1);
        m_updatesIdleWait->addItem(tr("5 minutes"), 5);
        m_updatesIdleWait->addItem(tr("15 minutes"), 15);
        const int storedMin = QSettings()
            .value(QStringLiteral("updates/autoInstallIdleMinutes"), 5).toInt();
        int sel = m_updatesIdleWait->findData(storedMin);
        if (sel < 0) sel = m_updatesIdleWait->findData(5);
        m_updatesIdleWait->setCurrentIndex(qMax(0, sel));
        connect(m_updatesIdleWait, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this](int) {
            QSettings().setValue(QStringLiteral("updates/autoInstallIdleMinutes"),
                                 m_updatesIdleWait->currentData().toInt());
        });
        updates->add(tr("Away means"), tr("No key and no mouse for this long."), m_updatesIdleWait, tr("idle minutes wait"));
    }

    // #116 — opt-in pre-release channel. Persist the flag and trigger a
    // re-check (mirrors autoCheck's decoupling). UpdateChecker reads
    // updates/betaChannel on its next check and falls back to stable when
    // no beta build / manifest is available.
    m_updatesBeta = new Switch;
    m_updatesBeta->setChecked(
        QSettings().value(QStringLiteral("updates/betaChannel"), false).toBool());
    connect(m_updatesBeta, &QCheckBox::toggled, this, [this](bool checked) {
        QSettings().setValue(QStringLiteral("updates/betaChannel"), checked);
        emit checkForUpdatesRequested();
    });
    updates->add(tr("Beta versions"), tr("New things earlier, now and then with a rough edge."), m_updatesBeta, tr("pre-release channel"));
}

void SettingsDialog::buildAccount()
{
    Section *account = page(Page::Account);

    auto *logout = new QPushButton(tr("Log out"));
    logout->setProperty("variant", "danger");
    connect(logout, &QPushButton::clicked, this, [this]() {
        m_auth->logout();
        accept();   // close the dialog
    });
    m_accountRow = account->add(tr("Signed in"), QString(), logout, tr("log out sign out user name"));

    m_serverRow = account->add(tr("Server"), QString(), nullptr, tr("address Nextcloud Talk version"));
    // Under the server (#185): "via <host>" while the app reaches it through one of the organisation's
    // other ways in. Hidden otherwise (refreshConnectedThrough); a switch itself makes no other sign.
    m_connectedThroughLabel = new QLabel;
    m_connectedThroughLabel->setTextFormat(Qt::PlainText);
    m_connectedThroughLabel->setProperty("role", "rowDesc");
    m_connectedThroughLabel->setVisible(false);
    m_serverRow->below(m_connectedThroughLabel);
    // One quiet line with a Use button per way in the organisation added that the user has not accepted
    // yet (#185, refreshEntryOffers). Hidden when there is none.
    m_entryOffers = new QWidget;
    auto *offersLayout = new QVBoxLayout(m_entryOffers);
    offersLayout->setContentsMargins(0, 4, 0, 0);
    offersLayout->setSpacing(4);
    m_entryOffers->setVisible(false);
    m_serverRow->below(m_entryOffers);
    if (Organisation *org = Organisation::instance())
        connect(org, &Organisation::changed, this, &SettingsDialog::refreshEntryOffers);

    // Not shown when this build has no phone-app link.
    if (!PhoneAppDialog::link().isEmpty()) {
        auto *phone = new QPushButton(tr("Show the code"));
        phone->setProperty("variant", "default");
        phone->setCursor(Qt::PointingHandCursor);
        connect(phone, &QPushButton::clicked, this, [this]() {
            // Parented to Settings, which runs modal: a dialog parented to the main
            // window would open behind it, blocked.
            PhoneAppDialog dlg(this);
            dlg.exec();
        });
        account->add(tr("TalQ for your phone"), tr("Scan a code with your Android phone to install it."), phone,
                     tr("Android mobile Play QR"));
    }
}

// ============================================================
// Populate helpers
// ============================================================

void SettingsDialog::populateDeviceCombos()
{
    // Block signals to avoid triggering activated() during repopulation
    m_micCombo->blockSignals(true);
    m_speakerCombo->blockSignals(true);
    m_cameraCombo->blockSignals(true);

    m_micCombo->clear();
    m_micCombo->addItems(m_deviceManager->audioInputNames());
    int micIdx = m_deviceManager->selectedAudioInput();
    if (micIdx >= 0 && micIdx < m_micCombo->count())
        m_micCombo->setCurrentIndex(micIdx);
    m_micCombo->setEnabled(m_micCombo->count() > 0);

    m_speakerCombo->clear();
    m_speakerCombo->addItems(m_deviceManager->audioOutputNames());
    int spkIdx = m_deviceManager->selectedAudioOutput();
    if (spkIdx >= 0 && spkIdx < m_speakerCombo->count())
        m_speakerCombo->setCurrentIndex(spkIdx);
    m_speakerCombo->setEnabled(m_speakerCombo->count() > 0);

    m_cameraCombo->clear();
    m_cameraCombo->addItems(m_deviceManager->videoInputNames());
    int camIdx = m_deviceManager->selectedVideoInput();
    if (camIdx >= 0 && camIdx < m_cameraCombo->count())
        m_cameraCombo->setCurrentIndex(camIdx);
    m_cameraCombo->setEnabled(m_cameraCombo->count() > 0);

    m_micCombo->blockSignals(false);
    m_speakerCombo->blockSignals(false);
    m_cameraCombo->blockSignals(false);

    populateCameraQualityCombo();
}

void SettingsDialog::populateCameraQualityCombo()
{
    if (!m_cameraQualityCombo) return;
    m_cameraQualityCombo->blockSignals(true);
    m_cameraQualityCombo->clear();

    const int idx = m_deviceManager->selectedVideoInput();
    const QVector<CameraMode> modes = m_deviceManager->cameraModes(idx);
    const CameraMode best = m_deviceManager->autoCameraMode(idx);

    Q_UNUSED(best);
    // Auto = let the camera negotiate (always starts). Explicit modes
    // below are opt-in overrides.
    m_cameraQualityCombo->addItem(tr("Automatic (recommended)"),
                                  QStringLiteral("auto"));
    for (const CameraMode &m : modes)
        m_cameraQualityCombo->addItem(m.label(), m.key());

    const QString choice = m_deviceManager->cameraQualityChoice();
    int sel = m_cameraQualityCombo->findData(choice);
    m_cameraQualityCombo->setCurrentIndex(sel >= 0 ? sel : 0);  // 0 = Auto
    m_cameraQualityCombo->setEnabled(m_cameraQualityCombo->count() > 1);

    m_cameraQualityCombo->blockSignals(false);

    // The dim-light option is per camera too: show the selected camera's.
    if (m_keepFullFpsCheck) {
        const QSignalBlocker block(m_keepFullFpsCheck);
        m_keepFullFpsCheck->setChecked(m_deviceManager->keepFullFpsInDimLight());
        m_keepFullFpsCheck->setEnabled(!m_deviceManager->videoInputs().isEmpty());
    }
}

void SettingsDialog::loadNotificationSettings()
{
    m_settings.beginGroup("Notifications");
    bool enabled = m_settings.value("enabled", true).toBool();
    QString style = m_settings.value("style", "popup").toString();
    // Migrate the pre-0.33 soundMode key if soundId isn't set yet.
    QString soundId = m_settings.value("soundId").toString();
    if (soundId.isEmpty()) {
        const QString old = m_settings.value("soundMode", "internal").toString();
        soundId = (old == "system") ? "system" : (old == "none") ? "none" : "chime";
    }
    m_settings.endGroup();

    m_notifEnabled->blockSignals(true);
    m_notifEnabled->setChecked(enabled);
    m_notifEnabled->blockSignals(false);

    m_countMuted->blockSignals(true);
    m_countMuted->setChecked(m_notifications->countMutedChats());
    m_countMuted->blockSignals(false);

    {
        const QSignalBlocker quiet(m_styleCombo);
        m_styleCombo->setCurrentIndex(qMax(0, m_styleCombo->findData(style)));
    }

    m_soundCombo->blockSignals(true);
    int idx = m_soundCombo->findData(soundId);
    if (idx < 0) idx = m_soundCombo->findData(QStringLiteral("chime"));
    m_soundCombo->setCurrentIndex(idx);
    m_soundCombo->blockSignals(false);

    // The Group sound: "Same as direct messages" (item 0) for an absent, "same" or unknown id; an
    // unknown one is left stored as it is (a newer TalQ may have written it).
    m_groupSoundCombo->blockSignals(true);
    int gidx = m_groupSoundCombo->findData(m_notifications->groupSoundId());
    if (gidx < 0) gidx = 0;
    m_groupSoundCombo->setCurrentIndex(gidx);
    m_groupSoundCombo->blockSignals(false);

    m_settings.beginGroup("Calls");
    const QString ringId = m_settings.value("incomingRingtone", "classic").toString();
    m_settings.endGroup();
    m_ringtoneCombo->blockSignals(true);
    int ridx = m_ringtoneCombo->findData(ringId);
    if (ridx < 0) ridx = m_ringtoneCombo->findData(QStringLiteral("classic"));
    m_ringtoneCombo->setCurrentIndex(ridx);
    m_ringtoneCombo->blockSignals(false);

    m_settings.beginGroup("Calls");
    const QString outRingId = m_settings.value("outgoingRingtone", "landline").toString();
    m_settings.endGroup();
    m_outgoingRingtoneCombo->blockSignals(true);
    int oidx = m_outgoingRingtoneCombo->findData(outRingId);
    if (oidx < 0) oidx = m_outgoingRingtoneCombo->findData(QStringLiteral("landline"));
    m_outgoingRingtoneCombo->setCurrentIndex(oidx);
    m_outgoingRingtoneCombo->blockSignals(false);
}

void SettingsDialog::loadGeneralSettings()
{
    m_settings.beginGroup("General");
    // What Windows will do, not what was chosen here last: the installer can set it too.
    bool autoStart = m_appSettings->isAutoStart();
    bool startMin = m_settings.value("startMinimized", false).toBool();
    const CloseBehavior::Mode closeMode =
        CloseBehavior::fromStored(m_settings.value(CloseBehavior::settingsKey()));
    bool linkPreviews = m_settings.value("linkPreviews", true).toBool();
    m_settings.endGroup();

    m_autoStart->blockSignals(true);
    m_autoStart->setChecked(autoStart);
    m_autoStart->blockSignals(false);

    m_startMinimized->blockSignals(true);
    m_startMinimized->setChecked(startMin);
    m_startMinimized->blockSignals(false);

    m_closeBehaviorCombo->blockSignals(true);
    m_closeBehaviorCombo->setCurrentIndex(
        qMax(0, m_closeBehaviorCombo->findData(CloseBehavior::id(closeMode))));
    m_closeBehaviorCombo->blockSignals(false);

    m_linkPreviews->blockSignals(true);
    m_linkPreviews->setChecked(linkPreviews);
    m_linkPreviews->blockSignals(false);

    if (m_themeCombo) {
        m_settings.beginGroup("Theme");
        QString tid = m_settings.value("theme",
            PainterTheme::themeId(PainterTheme::Theme::Vivid)).toString();
        m_settings.endGroup();
        int idx = m_themeCombo->findData(tid);
        m_themeCombo->blockSignals(true);
        m_themeCombo->setCurrentIndex(idx < 0 ? 2 : idx);
        m_themeCombo->blockSignals(false);
        if (m_themeCards) m_themeCards->update();
    }

    if (m_accountViewCombo) {
        const QSignalBlocker quiet(m_accountViewCombo);
        m_accountViewCombo->setCurrentIndex(qMax(0, m_accountViewCombo->findData(
            talq::accounts::id(talq::accounts::view(m_settings)))));
        const QSettings accounts(QStringLiteral("TalkQt"), QStringLiteral("TalkQt"));
        m_accountViewRow->setAvailable(talq::accounts::list(accounts).size() > 1);
    }

    if (m_chatListCombo && m_topicViewCombo) {
        const QSignalBlocker quietList(m_chatListCombo), quietTopics(m_topicViewCombo);
        m_chatListCombo->setCurrentIndex(qMax(0, m_chatListCombo->findData(
            talq::topicview::id(talq::topicview::listMode(m_settings)))));
        m_topicViewCombo->setCurrentIndex(qMax(0, m_topicViewCombo->findData(
            talq::topicview::id(talq::topicview::defaultView(m_settings)))));
    }

    if (m_chatPatternCombo) {
        // The picker's previews follow the theme in force now.
        const PainterTheme th = activeTheme();
        for (int i = 0; i < m_chatPatternCombo->count(); ++i) {
            const ChatPattern::Kind k = ChatPattern::fromId(m_chatPatternCombo->itemData(i).toString());
            m_chatPatternCombo->setItemIcon(i, QIcon(chatPatternSwatch(
                k, th, m_chatPatternCombo->iconSize(), devicePixelRatioF())));
        }
        const QString cur = ChatPattern::id(ChatPattern::fromId(
            m_settings.value(ChatPattern::settingsKey()).toString()));
        m_chatPatternCombo->blockSignals(true);
        m_chatPatternCombo->setCurrentIndex(qMax(0, m_chatPatternCombo->findData(cur)));
        m_chatPatternCombo->blockSignals(false);
    }
}

void SettingsDialog::setFolderSyncUi(const FolderSyncUi &ui)
{
    // Defensive: the three exist once the constructor has built the General tab.
    if (!m_folderSync || !m_folderSyncStatus || !m_folderSyncNow)
        return;

    {
        // A programmatic change must never reach folderSyncToggled (spec D35): the
        // revert after a refused first sync would otherwise re-enter disable().
        const QSignalBlocker blocker(m_folderSync);
        m_folderSync->setChecked(ui.enabled);
    }
    // The whole row is off while there is nothing to sync into, and says why.
    m_folderSync->setEnabled(ui.available);

    const QString status = ui.available ? ui.statusText : ui.whyNot;
    m_folderSyncStatus->setText(status);
    m_folderSyncStatus->setVisible(!status.isEmpty());
    // The status label cannot take focus, so a screen reader user on the switch
    // would never reach it; the switch carries the same words as its description.
    m_folderSync->setAccessibleDescription(status);

    m_folderSyncNow->setVisible(ui.enabled && ui.canSyncNow);
    m_folderSyncNow->setEnabled(ui.available);
}

void SettingsDialog::setSettingsSyncUi(const SettingsSyncUi &ui)
{
    if (!m_settingsSync || !m_settingsSyncStatus || !m_settingsSyncNow)
        return;
    {
        // A programmatic change must never reach settingsSyncToggled: the revert after a refused
        // first sync would otherwise re-enter disable().
        const QSignalBlocker blocker(m_settingsSync);
        m_settingsSync->setChecked(ui.enabled);
    }
    m_settingsSync->setEnabled(ui.available);
    m_settingsSyncStatus->setText(ui.statusText);
    m_settingsSyncStatus->setVisible(!ui.statusText.isEmpty());
    // The status label cannot take focus; the switch carries the same words for a screen reader.
    m_settingsSync->setAccessibleDescription(ui.statusText);
    m_settingsSyncNow->setVisible(ui.enabled && ui.canSyncNow);
    m_settingsSyncNow->setEnabled(ui.available);
}

void SettingsDialog::setDebugLogUi(const DebugLogUi &ui)
{
    if (!m_debugLogHost || !m_debugLogSend || !m_debugLogStatus)
        return;
    m_debugLogHost->setAvailable(ui.visible);
    m_debugLogSend->setEnabled(ui.visible && !ui.busy);
    if (m_debugLogNote) {
        m_debugLogNote->setReadOnly(ui.busy);
        if (ui.sent) m_debugLogNote->clear();   // it went with the file; a failed send keeps it for the retry
    }
    m_debugLogStatus->setText(ui.status);
    // The label cannot take focus; the button carries the same words for a screen reader.
    m_debugLogSend->setAccessibleDescription(ui.status);
}

void SettingsDialog::reloadSyncedSettings()
{
    // Both loaders set every control under blockSignals, so nothing here is read as a pick.
    loadGeneralSettings();
    loadNotificationSettings();
    reloadBackgroundControls();   // the call background (#225)
}

void SettingsDialog::reloadBackgroundControls()
{
    if (!m_bgModeCombo || !m_bgImageGrid)
        return;   // the Background tab is not built
    m_settings.beginGroup("Talk/Backgrounds");
    const bool    enabled = m_settings.value("virtualBackgroundEnabled", false).toBool();
    const QString type    = m_settings.value("virtualBackgroundType", "blur").toString();
    const QString url     = m_settings.value("virtualBackgroundUrl", QString()).toString();
    m_settings.endGroup();
    {
        // Blocked: the grid's itemSelectionChanged WRITES the url and the combo's handlers write
        // the mode; neither may run for a value that settings sync has just stored.
        const QSignalBlocker comboBlock(m_bgModeCombo);
        const QSignalBlocker gridBlock(m_bgImageGrid);
        const int idx = m_bgModeCombo->findData(enabled ? type : QStringLiteral("off"));
        m_bgModeCombo->setCurrentIndex(idx < 0 ? 0 : idx);
        QListWidgetItem *match = nullptr;
        for (int i = 0; i < m_bgImageGrid->count(); ++i) {
            if (m_bgImageGrid->item(i)->data(Qt::UserRole).toString() == url) {
                match = m_bgImageGrid->item(i);
                break;
            }
        }
        if (match)
            m_bgImageGrid->setCurrentItem(match);
    }
    if (m_bgImagePathLabel) {
        m_bgImagePathLabel->setText(url.isEmpty() || url.startsWith(QStringLiteral(":/"))
            ? tr("(none — pick a bundled background above, or browse for your own)")
            : QFileInfo(url).fileName());
    }
    if (m_bgImageSection)
        m_bgImageSection->setVisible(enabled && type == QLatin1String("image"));
    if (m_blurRow)
        m_blurRow->setAvailable(enabled && type == QLatin1String("blur"));
    if (m_bgPreviewSource && m_bgPreviewSource->isRunning())
        syncBgPreview();   // retargets the running preview, or stops it for Off
}

// ═══════════════════════════════════════════════════════
// Phone — inbound-call screen-pop
// ═══════════════════════════════════════════════════════

void SettingsDialog::setCtiService(CtiService *cti)
{
    m_cti = cti;
    if (!m_cti)
        return;

    connect(m_cti, &CtiService::pairingMessage, this,
            [this](const QString &message, bool isError) {
        if (!m_ctiStatus) return;
        m_ctiStatus->setText(message);
        // Errors are the only thing worth colouring here; danger-as-text is
        // already scored by the theme conformance suite.
        const PainterTheme th = activeTheme();
        m_ctiStatus->setStyleSheet(
            QStringLiteral("color: %1;").arg(isError ? th.danger.name()
                                                     : th.textSecondary.name()));
        if (m_ctiPairBtn) m_ctiPairBtn->setEnabled(true);
    });

    connect(m_cti, &CtiService::pairingSucceeded, this,
            [this](const QString &displayName, const QString &extension) {
        if (m_ctiEnabled) m_ctiEnabled->setChecked(true);
        if (m_ctiUnpairBtn) m_ctiUnpairBtn->setVisible(true);
        if (!m_ctiStatus) return;
        m_ctiStatus->setText(extension.isEmpty()
            ? tr("Paired as %1.").arg(displayName)
            : tr("Paired as %1 on extension %2.").arg(displayName, extension));
    });

    // Now that the service exists, the status line can finally tell the truth.
    connect(m_cti, &CtiService::statusChanged, this,
            &SettingsDialog::refreshCtiStatusLabel);
    refreshCtiStatusLabel();
}

void SettingsDialog::refreshCtiStatusLabel()
{
    if (!m_ctiStatus)
        return;

    if (m_ctiUnpairBtn)
        m_ctiUnpairBtn->setVisible(!CtiService::token().isEmpty());

    // Named states, not one "not connected right now" for six different
    // realities. A user who is told which of these it is can act; a user told
    // only that it is "not connected" re-pairs at random, which is exactly the
    // loop that wasted an afternoon.
    QString text;
    if (CtiService::token().isEmpty()) {
        text = tr("This device is not paired yet.");
    } else if (ShiftStatusService::keyRefused()) {
        text = tr("This device is no longer authorised. Pair it again.");
    } else if (CtiService::serverUrl().isEmpty()) {
        text = tr("Paired, but no call service address is set.");
    } else if (!m_cti) {
        // Called from buildPhoneTab(), before the service is handed over.
        // Claim nothing we cannot know.
        text = tr("Paired, but not connected right now.");
    } else {
        switch (m_cti->health()) {
        case CtiClient::Health::Connected:
            text = m_cti->extension().isEmpty()
                       ? tr("Paired and connected.")
                       : tr("Paired and connected on extension %1.").arg(m_cti->extension());
            break;
        case CtiClient::Health::RefusedNoExtension:
            // The one case where re-pairing provably cannot help, so say so
            // rather than leaving the Pair button looking like the answer.
            text = tr("Paired, but no phone extension is linked to your account. "
                      "Ask an administrator to link one — pairing again will not "
                      "fix it.");
            break;
        case CtiClient::Health::RefusedUnauthorised:
            text = tr("This device is no longer authorised. Pair it again.");
            break;
        case CtiClient::Health::Connecting:
            text = tr("Paired. Trying to reach the call service…");
            break;
        case CtiClient::Health::Reconnecting:
            text = tr("Paired, but the connection dropped. Reconnecting…");
            break;
        case CtiClient::Health::Off:
            text = tr("Paired, but call pop-ups are switched off.");
            break;
        }
    }
    m_ctiStatus->setText(text);

    const PainterTheme th = activeTheme();
    m_ctiStatus->setStyleSheet(QStringLiteral("color: %1;").arg(th.textSecondary.name()));
}

void SettingsDialog::buildPhone()
{
    Section *phone = page(Page::Phone);

    m_ctiEnabled = new Switch;
    m_ctiEnabled->setChecked(CtiService::enabledSetting());
    connect(m_ctiEnabled, &QCheckBox::toggled, this, [this](bool checked) {
        CtiService::setEnabledSetting(checked);
        if (m_cti) {
            if (checked) m_cti->start();
            else         m_cti->stop();
        }
    });
    phone->add(tr("Show who is calling"), tr("A card with the caller's details when your desk phone rings."), m_ctiEnabled, tr("caller card PBX extension"));

    m_ctiPairBtn = new QPushButton(tr("Pair"));
    m_ctiPairBtn->setProperty("variant", "default");
    connect(m_ctiPairBtn, &QPushButton::clicked, this, [this]() {
        if (!m_cti) return;
        // Save whatever is typed first: pairing needs the customer-system
        // address, and losing a call because a field was never committed is a
        // silly way to fail.
        if (m_ctiErpUrl)
            CtiService::setErpBaseUrl(QUrl(m_ctiErpUrl->text().trimmed()));
        if (m_ctiServerUrl)
            CtiService::setServerUrl(QUrl(m_ctiServerUrl->text().trimmed()));
        m_ctiPairBtn->setEnabled(false);
        if (m_ctiStatus) m_ctiStatus->setText(tr("Starting…"));
        m_cti->beginPairing();
    });
    

    // Unpairing had no control at all: CtiService::clearToken() existed and
    // nothing ever called it, so a device could be paired but never un-paired
    // without editing the registry. It matters for a shared or reassigned
    // desk, where the token belongs to whoever approved it.
    m_ctiUnpairBtn = new QPushButton(tr("Unpair"));
    m_ctiUnpairBtn->setProperty("variant", "default");
    connect(m_ctiUnpairBtn, &QPushButton::clicked, this, [this]() {
        if (QMessageBox::question(
                this, tr("Unpair this device"),
                tr("Call pop-ups will stop until you pair again. Continue?"))
            != QMessageBox::Yes)
            return;
        CtiService::clearToken();
        if (m_cti) m_cti->stop();
        if (m_ctiUnpairBtn) m_ctiUnpairBtn->setVisible(false);
        refreshCtiStatusLabel();
    });
    auto *buttons = new QWidget;
    auto *buttonsLayout = new QHBoxLayout(buttons);
    buttonsLayout->setContentsMargins(0, 0, 0, 0);
    buttonsLayout->setSpacing(8);
    buttonsLayout->addWidget(m_ctiUnpairBtn);
    buttonsLayout->addWidget(m_ctiPairBtn);
    Row *pairing = phone->add(tr("This computer"),
        tr("Pairing opens your browser and asks you to approve. Your extension comes from your account, not from this "
           "computer."), buttons, tr("pair unpair authorise device ERP desk phone shift status"));

    m_ctiStatus = new QLabel;
    m_ctiStatus->setWordWrap(true);
    // Filled in by refreshCtiStatusLabel(), which is also called again from
    // setCtiService() once the live service exists -- see the note there.
    refreshCtiStatusLabel();
    pairing->below(m_ctiStatus);

    phone->startMore();
    m_ctiServerUrl = new QLineEdit;
    m_ctiServerUrl->setPlaceholderText(QStringLiteral("wss://pbx.example.com:8790"));
    // The EFFECTIVE value, so an organisation's install shows its own address already
    // filled in rather than an empty box the user is expected to guess at.
    m_ctiServerUrl->setText(CtiService::serverUrl().toString());
    connect(m_ctiServerUrl, &QLineEdit::editingFinished, this, [this]() {
        CtiService::setServerUrl(QUrl(m_ctiServerUrl->text().trimmed()));
        if (m_cti) m_cti->start();
    });
    phone->add(tr("Call service address"), tr("Given by whoever runs your phone system."), m_ctiServerUrl, tr("PBX server"));

    m_ctiErpUrl = new QLineEdit;
    m_ctiErpUrl->setPlaceholderText(QStringLiteral("https://erp.example.com"));
    m_ctiErpUrl->setText(CtiService::erpBaseUrl().toString());
    connect(m_ctiErpUrl, &QLineEdit::editingFinished, this, [this]() {
        CtiService::setErpBaseUrl(QUrl(m_ctiErpUrl->text().trimmed()));
    });
    phone->add(tr("Customer system address"), tr("Where the caller's details come from."), m_ctiErpUrl, tr("ERP CRM"));

}

void SettingsDialog::showInterfaceScale(double scale)
{
    if (!m_interfaceScaleCombo)
        return;
    const QSignalBlocker block(m_interfaceScaleCombo);
    m_interfaceScaleCombo->setCurrentIndex(talq::zoom::nearestStep(scale));
}
