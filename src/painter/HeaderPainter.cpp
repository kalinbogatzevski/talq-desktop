#include "HeaderPainter.h"
#include "core/ApiClient.h"
#include "core/AvatarFetchPolicy.h"
#include "core/ConversationKind.h"
#include "core/SignalingClient.h"
#include "core/ShiftStatusService.h"
#include "painter/ShiftColor.h"
#include "core/TooltipText.h"
#include "painter/VectorIcons.h"
#include <QFile>
#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QSvgRenderer>
#include <QPaintEvent>
#include <QMouseEvent>
#include <QHoverEvent>
#include <QHelpEvent>
#include <QNetworkReply>
#include <QFontMetrics>
#include <QCursor>
#include <QDateTime>
#include <QToolTip>
#include <QtMath>
#include <QTimer>
#include <QLinearGradient>

namespace {
// How long a running call has lasted: "m:ss", or "h:mm:ss" from an hour on.
QString callElapsedText(qint64 secs)
{
    const qint64 h = secs / 3600;
    const qint64 m = (secs % 3600) / 60;
    const qint64 s = secs % 60;
    if (h > 0)
        return QStringLiteral("%1:%2:%3").arg(h)
            .arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
}
} // namespace

// ═══════════════════════════════════════════════════════
// Constructor
// ═══════════════════════════════════════════════════════

HeaderPainter::HeaderPainter(QWidget *parent)
    : QWidget(parent)
    , m_theme(m_darkMode, 1.0)
{
    setAttribute(Qt::WA_Hover);
    setMouseTracking(true);
    setFixedHeight(HeaderHeight);

    // Loading line: a slow-link delay gate (the line only appears if the fetch
    // actually drags, so a fast cache-only open never flashes it) + an anim
    // timer that sweeps the bright segment across, browser/messenger-style.
    m_loadingDelayTimer = new QTimer(this);
    m_loadingDelayTimer->setSingleShot(true);
    m_loadingDelayTimer->setInterval(250);
    connect(m_loadingDelayTimer, &QTimer::timeout, this, [this]() {
        if (!m_loading) return;
        m_lineVisible = true;
        if (!m_loadingAnimTimer->isActive()) m_loadingAnimTimer->start();
        update();
    });
    m_loadingAnimTimer = new QTimer(this);
    m_loadingAnimTimer->setInterval(16);   // ~60 fps for a smooth sweep
    connect(m_loadingAnimTimer, &QTimer::timeout, this, [this]() {
        m_loadingPhase += 0.012;            // ~1.4 s per sweep
        if (m_loadingPhase > 1.0) m_loadingPhase -= 1.0;
        update();
    });

    // Ticks the "Join call · m:ss" pill. Runs only while a call with a known
    // start time is offered (setCallInProgress).
    m_callClock = new QTimer(this);
    m_callClock->setInterval(1000);
    connect(m_callClock, &QTimer::timeout, this, [this]() { update(); });
}

// ═══════════════════════════════════════════════════════
// Property setters (all follow same pattern: guard, set, update, emit)
// ═══════════════════════════════════════════════════════

void HeaderPainter::setConversationName(const QString &v) {
    if (m_conversationName == v) return;
    m_conversationName = v;
    update();
}

void HeaderPainter::setConversationUserId(const QString &v) {
    if (m_conversationUserId == v) return;
    m_conversationUserId = v;
    update();
}

QString HeaderPainter::avatarKey() const
{
    return talq::avatarfetch::headerCacheKey(m_conversationType, m_conversationUserId,
                                             m_conversationToken);
}

void HeaderPainter::setAvatarImage(const QImage &img, qint64 fetchedMs) {
    // The sidebar's picture for the conversation just opened
    // (MainWindow::onConversationSelected is the only caller), so the header shows
    // it at once instead of a letter until its own download lands. It comes from
    // the same address the header would download (avatarfetch::isPersonPicture) and
    // is masked by the sidebar for the same type, at the sidebar's size: scaled to
    // the header's once here, not in every paint.
    const QString key = avatarKey();
    if (img.isNull() || key.isEmpty())
        return;
    // Never replace a picture of ours that is as new or newer: after a window
    // activation the sidebar's copy is stamped 0 while the header may already
    // hold the fresh one.
    const auto held = m_avatarCache.constFind(key);
    if (held != m_avatarCache.constEnd() && !held.value().isNull()
        && m_avatarFetchedMs.value(key, 0) >= fetchedMs)
        return;
    m_avatarCache[key] = img.width() == AvatarSize
        ? img
        : img.scaled(AvatarSize, AvatarSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    // The sidebar's stamp, not "now": a picture the sidebar fetched 14 minutes ago
    // (or one marked stale) is refreshed on that clock, not held for 15 more.
    m_avatarFetchedMs[key] = fetchedMs;
    update();
}

void HeaderPainter::setConversationType(int v) {
    if (m_conversationType == v) return;
    m_conversationType = v;
    update();
}

void HeaderPainter::setPeerStatus(const QString &state, const QString &message, const QString &icon)
{
    if (m_peerStatus == state && m_peerStatusMessage == message && m_peerStatusIcon == icon)
        return;
    m_peerStatus = state;
    m_peerStatusMessage = message;
    m_peerStatusIcon = icon;
    update();
}

void HeaderPainter::setActiveThreadId(int v) {
    if (m_activeThreadId == v) return;
    m_activeThreadId = v;
    update();
}

void HeaderPainter::setActiveThreadTitle(const QString &v) {
    if (m_activeThreadTitle == v) return;
    m_activeThreadTitle = v;
    update();
}

void HeaderPainter::setActiveThreadColor(int v) {
    if (m_activeThreadColor == v) return;
    m_activeThreadColor = v;
    update();
}

void HeaderPainter::setIsInTopicMode(bool v) {
    if (m_isInTopicMode == v) return;
    m_isInTopicMode = v;
    update();
}

void HeaderPainter::setConversationToken(const QString &v) {
    if (m_conversationToken == v) return;
    m_conversationToken = v;
    update();
}

void HeaderPainter::setMessageCount(int v) {
    if (m_messageCount == v) return;
    m_messageCount = v;
    update();
}

void HeaderPainter::setLoading(bool v) {
    if (m_loading == v) return;
    m_loading = v;
    if (v) {
        // Arm the slow-link gate; the line only appears if still loading when
        // it fires.
        if (!m_lineVisible && !m_loadingDelayTimer->isActive())
            m_loadingDelayTimer->start();
    } else {
        // Fetch finished — drop the line and stop animating.
        m_loadingDelayTimer->stop();
        m_loadingAnimTimer->stop();
        m_lineVisible = false;
    }
    update();
}

void HeaderPainter::paintLoadingLine(QPainter *p)
{
    if (!m_lineVisible) return;
    const qreal h = 2.5;
    const qreal y = HeaderHeight - h;
    // Faint full-width track.
    QColor track = m_theme.accent; track.setAlphaF(0.14);
    p->setPen(Qt::NoPen);
    p->fillRect(QRectF(0, y, width(), h), track);
    // Bright accent segment sweeping left -> right (indeterminate, browser-style).
    const qreal segW = qMax<qreal>(60.0, width() * 0.30);
    const qreal x = -segW + (width() + segW) * m_loadingPhase;
    QColor a0 = m_theme.accent; a0.setAlphaF(0.0);
    QColor a1 = m_theme.accent; a1.setAlphaF(0.95);
    QLinearGradient g(x, 0, x + segW, 0);
    g.setColorAt(0.0, a0);
    g.setColorAt(0.5, a1);
    g.setColorAt(1.0, a0);
    p->fillRect(QRectF(x, y, segW, h), g);
}

void HeaderPainter::setTypingUser(const QString &v) {
    if (m_typingUser == v) return;
    m_typingUser = v;
    update();
}

void HeaderPainter::setIsTyping(bool v) {
    if (m_isTyping == v) return;
    m_isTyping = v;
    update();
}

void HeaderPainter::setCallState(int v) {
    if (m_callState == v) return;
    m_callState = v;
    // The next call starts at 0:00: while it rings nobody counts yet, and the last call's time stood there.
    if (v == 0) m_callDuration = 0;
    update();
}

void HeaderPainter::setCallDuration(int v) {
    if (m_callDuration == v) return;
    m_callDuration = v;
    update();
}

void HeaderPainter::setCallsAvailable(bool v) {
    if (m_callsAvailable == v) return;
    m_callsAvailable = v;
    update();
}

void HeaderPainter::setCallInProgress(bool running, qint64 startedSecs) {
    if (!running) startedSecs = 0;
    if (m_callInProgress == running && m_callStartedSecs == startedSecs) return;
    m_callInProgress = running;
    m_callStartedSecs = startedSecs;
    if (running && startedSecs > 0) m_callClock->start();
    else m_callClock->stop();
    update();
}

void HeaderPainter::setCallsUnavailableReason(const QString &v) {
    if (m_callsUnavailableReason == v) return;
    m_callsUnavailableReason = v;
    update();
}

void HeaderPainter::setDarkMode(bool v) {
    if (m_darkMode == v) return;
    m_darkMode = v;
    m_theme = PainterTheme(m_darkMode, 1.0);
    update();
}

void HeaderPainter::setTheme(PainterTheme::Theme t) {
    if (m_themeId == t) return;
    m_themeId = t;
    m_theme = PainterTheme(t, 1.0);
    update();
}

void HeaderPainter::setApi(ApiClient *api) {
    if (api == m_api) return;
    m_api = api;
}

void HeaderPainter::setShiftStatus(ShiftStatusService *shiftStatus) {
    if (shiftStatus == m_shiftStatus) return;
    if (m_shiftStatus) disconnect(m_shiftStatus, nullptr, this, nullptr);
    m_shiftStatus = shiftStatus;
    update();
    // Repaint when a batch lands, so the chip appears without waiting for the
    // next conversation switch — same reasoning as setSignaling below.
    if (m_shiftStatus) {
        connect(m_shiftStatus, &ShiftStatusService::statusesChanged,
                this, qOverload<>(&QWidget::update));
    }
}

void HeaderPainter::setSignaling(SignalingClient *signaling) {
    if (signaling == m_signaling) return;
    m_signaling = signaling;
    // Repaint when a peer's TalQ identity arrives so the header subtitle
    // updates without waiting for the next conversation switch.
    if (m_signaling) {
        connect(m_signaling, &SignalingClient::peerClientInfoChanged,
                this, [this]() { update(); });
    }
}

// ═══════════════════════════════════════════════════════
// PAINT
// ═══════════════════════════════════════════════════════

void HeaderPainter::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    QPainter *painter = &p;

    const qreal w = width();
    const qreal h = height();
    const qreal padLeft = PainterTheme::spacingLarge;
    const qreal padRight = PainterTheme::spacingXLarge;
    const qreal spacing = PainterTheme::spacingSmall;

    // Background
    painter->fillRect(QRectF(0, 0, w, h), m_theme.bgPrimary);

    // Bottom border
    painter->setPen(Qt::NoPen);
    painter->setBrush(m_theme.divider);
    painter->drawRect(QRectF(0, h - 1, w, 1));

    // Chat-history loading line along the bottom edge (browser/messenger style).
    // Sits where no other header content paints, so z-order is fine here.
    paintLoadingLine(painter);

    // Clear hit-test rects
    m_backBtnRect = QRectF();
    m_audioCallRect = QRectF();
    m_videoCallRect = QRectF();
    m_searchBtnRect = QRectF();
    m_remindersBtnRect = QRectF();
    m_infoBtnRect = QRectF();
    m_topicBtnRect = QRectF();
    m_avatarRect = QRectF();

    qreal x = padLeft;

    // ── Back button (visible when viewing a thread) ──
    bool showBackBtn = m_activeThreadId > 0;
    if (showBackBtn) {
        qreal smallBtn = 30;
        qreal btnYSmall = (h - smallBtn) / 2.0;
        m_backBtnRect = QRectF(x, btnYSmall, smallBtn, smallBtn);
        paintBackButton(painter, m_backBtnRect,
                        m_hoveredButton == 1, m_pressedButton == 1);
        x += smallBtn + spacing;
    }

    // ── Topic color dot ──
    bool isViewingTopic = m_isInTopicMode && m_activeThreadId > 0;
    if (isViewingTopic) {
        qreal dotY = (h - TopicDotSize) / 2.0;
        painter->setPen(Qt::NoPen);
        painter->setBrush(PainterTheme::topicColor(m_activeThreadColor));
        painter->drawEllipse(QRectF(x, dotY, TopicDotSize, TopicDotSize));
        x += TopicDotSize + spacing;
    }

    // ── Avatar ──
    if (!m_conversationName.isEmpty()) {
        qreal avatarY = (h - AvatarSize) / 2.0;
        QRectF avatarRect(x, avatarY, AvatarSize, AvatarSize);
        paintAvatar(painter, avatarRect);
        m_avatarRect = avatarRect;   // clickable: the picture opens large
        x += AvatarSize + spacing;
    }

    // ── Right side: call buttons, loading indicators ──
    // Compute right-side content first so we know where text area ends
    qreal rightX = w - padRight;

    // Background polling doesn't need a header indicator — the sidebar row
    // already surfaces new-message state. Earlier builds drew "•••" or "↻"
    // here; both read as out-of-place menu chrome next to the call buttons.

    // Active call indicator
    if (m_callState > 0) {
        int m = m_callDuration / 60;
        int s = m_callDuration % 60;
        QString durText = QStringLiteral("\U0001F4DE ") +
            (m < 10 ? QStringLiteral("0") : QString()) + QString::number(m) +
            QStringLiteral(":") +
            (s < 10 ? QStringLiteral("0") : QString()) + QString::number(s);
        QFont durFont;
        durFont.setPixelSize(m_theme.fontSizeTiny);
        QFontMetrics fm(durFont);
        qreal textW = fm.horizontalAdvance(durText);
        rightX -= textW + spacing;
        painter->setFont(durFont);
        painter->setPen(m_theme.online);
        painter->drawText(QRectF(rightX, 0, textW, h), Qt::AlignVCenter, durText);
    }

    // Calls unavailable label (1:1, not in call, calls not available)
    if (m_conversationType == 1 && !m_callsAvailable && m_callState == 0) {
        QString unavailText = tr("Calls unavailable");
        QFont unavailFont;
        unavailFont.setPixelSize(m_theme.fontSizeTiny);
        QFontMetrics fm(unavailFont);
        qreal textW = fm.horizontalAdvance(unavailText);
        rightX -= textW + spacing;
        painter->setFont(unavailFont);
        painter->setPen(m_theme.textMuted);
        painter->drawText(QRectF(rightX, 0, textW, h), Qt::AlignVCenter, unavailText);
    }

    // Call buttons. 1:1 (type 1) shows them only when the peer is callable
    // (m_callsAvailable); group (2) and public (3) rooms are ALWAYS callable —
    // anyone can start/join a group call — so show the buttons there too. This
    // is the group-call entry point (the buttons start a group call via the MCU
    // on the same conversation token). Exclude changelog (4) / note-to-self (6).
    const bool isGroupRoom = (m_conversationType == 2 || m_conversationType == 3);
    const bool callable = (m_conversationType == 1 && m_callsAvailable) || isGroupRoom;
    if (callable && m_callState == 0) {
        // Video call button
        qreal btnY = (h - ButtonSize) / 2.0;
        rightX -= ButtonSize;
        m_videoCallRect = QRectF(rightX, btnY, ButtonSize, ButtonSize);
        paintCallButton(painter, m_videoCallRect, m_theme.accent,
                        QStringLiteral("\uE714"),
                        m_hoveredButton == 3, m_pressedButton == 3);   // Video camera
        rightX -= spacing;

        if (m_callInProgress) {
            // A call is running here and this app is in none: the audio button
            // becomes a labelled "Join call" pill, with how long the call has run
            // when the server says when it started. It keeps the audio button's
            // id (2), so its click joins exactly as that button starts a call;
            // the video button beside it joins with the camera on.
            QFont pillFont = m_theme.bodyFont();
            pillFont.setPixelSize(m_theme.fontSizeSmall);
            pillFont.setWeight(QFont::DemiBold);
            const QFontMetricsF pillFM(pillFont);
            // Every digit is measured as its widest, so the pill does not twitch
            // as the seconds tick (it grows only when a digit is added).
            auto pillWidth = [&pillFM](const QString &text) {
                QString widest = text;
                for (QChar &ch : widest)
                    if (ch.isDigit()) ch = QLatin1Char('0');
                return qreal(qCeil(10 + 14 + 6 + pillFM.horizontalAdvance(widest) + 12));
            };
            // The title keeps at least 120 px: a narrow header drops the time
            // first, then the label (search, reminders and info still sit left
            // of the pill). Without a label the plain audio button stands in,
            // its handset green at rest so the running call still shows; its
            // tooltip says it joins.
            const qreal toolsW = m_conversationToken.isEmpty() ? 0 : 3 * (ButtonSize + spacing);
            auto leavesTitleRoom = [&](qreal needW) { return rightX - needW - toolsW - x >= 120; };
            QString label = tr("Join call");
            if (!leavesTitleRoom(pillWidth(label))) {
                label.clear();
            } else if (m_callStartedSecs > 0) {
                // Clamped: a clock behind the server's must not show a negative time.
                const qint64 secs = qMax<qint64>(0, QDateTime::currentSecsSinceEpoch()
                                                        - m_callStartedSecs);
                const QString timed = tr("Join call \u00B7 %1").arg(callElapsedText(secs));
                if (leavesTitleRoom(pillWidth(timed)))
                    label = timed;
            }
            if (label.isEmpty()) {
                rightX -= ButtonSize;
                m_audioCallRect = QRectF(rightX, btnY, ButtonSize, ButtonSize);
                paintCallButton(painter, m_audioCallRect, m_theme.success,
                                QStringLiteral("\uE717"),
                                m_hoveredButton == 2, m_pressedButton == 2,
                                m_theme.success);   // Phone, green at rest
            } else {
                const qreal pillW = pillWidth(label);
                rightX -= pillW;
                m_audioCallRect = QRectF(rightX, btnY, pillW, ButtonSize);
                paintJoinCallPill(painter, m_audioCallRect, label, pillFont,
                                  m_hoveredButton == 2, m_pressedButton == 2);
            }
            rightX -= spacing;
        } else {
            // Audio call button
            rightX -= ButtonSize;
            m_audioCallRect = QRectF(rightX, btnY, ButtonSize, ButtonSize);
            paintCallButton(painter, m_audioCallRect, m_theme.success,
                            QStringLiteral("\uE717"),
                            m_hoveredButton == 2, m_pressedButton == 2);   // Phone
            rightX -= spacing;
        }
    }

    // Search button (shown when a conversation is active)
    if (!m_conversationToken.isEmpty()) {
        qreal btnY = (h - ButtonSize) / 2.0;
        rightX -= ButtonSize;
        m_searchBtnRect = QRectF(rightX, btnY, ButtonSize, ButtonSize);
        paintCallButton(painter, m_searchBtnRect, m_theme.accent,
                        QStringLiteral("\uE721"),
                        m_hoveredButton == 4, m_pressedButton == 4);   // Search / magnifier
        rightX -= spacing;
    }

    // Reminders button (always available when a chat is open)
    if (!m_conversationToken.isEmpty()) {
        qreal btnY = (h - ButtonSize) / 2.0;
        rightX -= ButtonSize;
        m_remindersBtnRect = QRectF(rightX, btnY, ButtonSize, ButtonSize);
        paintCallButton(painter, m_remindersBtnRect, m_theme.accent,
                        QStringLiteral("\uEA8F"),
                        m_hoveredButton == 5, m_pressedButton == 5);   // Reminder (bell)
        rightX -= spacing;
    }

    // Conversation info button (always available when a chat is open)
    if (!m_conversationToken.isEmpty()) {
        qreal btnY = (h - ButtonSize) / 2.0;
        rightX -= ButtonSize;
        m_infoBtnRect = QRectF(rightX, btnY, ButtonSize, ButtonSize);
        paintCallButton(painter, m_infoBtnRect, m_theme.accent,
                        QStringLiteral("\uE946"),
                        m_hoveredButton == 6, m_pressedButton == 6);   // Info (circle-i)
        rightX -= spacing;
    }

    if (m_offersTopic && !m_conversationToken.isEmpty()) {
        qreal btnY = (h - ButtonSize) / 2.0;
        rightX -= ButtonSize;
        m_topicBtnRect = QRectF(rightX, btnY, ButtonSize, ButtonSize);
        paintCallButton(painter, m_topicBtnRect, m_theme.accent, QStringLiteral("#"),   // a topic's mark everywhere
                        m_hoveredButton == 8, m_pressedButton == 8);
        rightX -= spacing;
    }

    // ── Text area: name + status ──
    qreal textLeft = x;
    qreal textRight = rightX - spacing;
    qreal textW = textRight - textLeft;
    if (textW < 20) return;  // too narrow to draw text

    // Title text
    QString titleText;
    if (m_activeThreadId > 0) {
        titleText = m_activeThreadTitle;
    } else if (!m_conversationName.isEmpty()) {
        titleText = m_conversationName;
    } else {
        titleText = tr("Select a conversation");
    }

    // Clean Inter title. Two-Lever Rule: the placeholder is differentiated
    // by the muted title color set below, not by italics or a serif.
    QFont titleFont = m_theme.bodyFont();
    titleFont.setPixelSize(m_theme.fontSizeLarge);
    titleFont.setWeight(QFont::DemiBold);
    QFontMetrics titleFM(titleFont);

    // Decide if we have a subtitle
    bool hasSubtitle = false;
    QString subtitleText;
    QColor subtitleColor = m_theme.textMuted;
    bool subtitleItalic = false;

    if (m_isTyping) {
        hasSubtitle = true;
        subtitleText = tr("%1 is typing...").arg(m_typingUser);
        subtitleColor = m_theme.accentText;   // accent differentiates typing (no italic)
    } else if (m_conversationType == 1 && !m_peerStatus.isEmpty()) {
        hasSubtitle = true;
        // Prefer rich status message/icon over plain state label
        if (!m_peerStatusMessage.isEmpty()) {
            subtitleText = m_peerStatusIcon.isEmpty()
                ? m_peerStatusMessage
                : m_peerStatusIcon + QLatin1Char(' ') + m_peerStatusMessage;
            subtitleColor = m_theme.textMuted;
        } else if (m_peerStatus == QStringLiteral("online")) {
            subtitleText = tr("Online");
            subtitleColor = m_theme.online;
        } else if (m_peerStatus == QStringLiteral("away")) {
            subtitleText = tr("Away");
            subtitleColor = m_theme.amber;  // warm secondary (away)
        } else if (m_peerStatus == QStringLiteral("dnd")) {
            subtitleText = tr("Do not disturb");
            subtitleColor = m_theme.danger;
        } else if (m_peerStatus == QStringLiteral("busy")) {
            // Nextcloud 30+ (a calendar meeting or a call); was shown as "Offline".
            subtitleText = tr("Busy");
            subtitleColor = m_theme.danger;
        } else {
            subtitleText = tr("Offline");
            subtitleColor = m_theme.textMuted;
        }
    } else if (isViewingTopic && !m_isTyping) {
        hasSubtitle = true;
        // %n drives Qt's plural machinery (numerus="yes" in the extracted
        // .ts, independent of the English source spelling); %1 stays a
        // normal placeholder translators can reorder relative to the count.
        // "%n messages" (not "%n message(s)") keeps today's no-.ts fallback
        // byte-identical to the pre-fix UI for every n, since numerus is
        // driven entirely by the n argument, not by spelling out "(s)". See
        // docs/superpowers/specs/2026-08-09-pre-1.0-cleanup-design.md,
        // "Slice C \u2014 i18n" for why this replaced hand-built concatenation.
        subtitleText = tr("%1 \u00B7 %n messages", "", m_messageCount).arg(m_conversationName);
        subtitleColor = m_theme.textSecondary;
    }

    // Surface the correspondent's TalQ client in 1-on-1 chats \u2014 appended to
    // the status line, or standalone if there is no status line. Persisted
    // peer identity (see SignalingClient) makes this reliable across sessions.
    //
    // It carries its OWN colour rather than inheriting subtitleColor. Appending
    // it to subtitleText left the version string painted in the presence state
    // colour, so "Online \u00B7 TalQ 0.68.2" rendered as one green run and the
    // client version read as part of the presence answer. It is a fact about
    // their build, not about their state: always muted.
    QString clientText;
    if (m_conversationType == 1 && m_signaling && !m_conversationUserId.isEmpty()) {
        QString tc = m_signaling->peerClientInfo(m_conversationUserId);
        if (tc.startsWith(QStringLiteral("TalQ"))) {
            tc.replace(QLatin1Char('/'), QLatin1Char(' '));   // "TalQ/0.25.6" \u2192 "TalQ 0.25.6"
            clientText = tc;
            hasSubtitle = true;
        }
    }

    // ── Shift chip ──────────────────────────────────────────────────────
    // Whether this colleague is actually working, as opposed to merely
    // reachable. It COMPOSES with presence rather than replacing it: they
    // answer different questions ("are they at work" vs "is the app open"),
    // and on a bad day the interesting case is exactly when they disagree.
    //
    // Typing NO LONGER suppresses it. That gate existed because the two shared
    // the status line and competed for the same pixels; on the name row they
    // never touch, and leaving it in blinked the pill off and on with every
    // typing burst -- motion that conveys nothing, on a surface whose whole
    // brief is to stay calm. Whether someone is at work does not change
    // because they started a sentence.
    //
    // It rides the NAME row, not the status row, and it is a real outlined
    // pill. Until 0.69.6 it was bare coloured text spliced into the front of
    // the presence line ("• On shift · Online · TalQ 0.68.2"), which failed
    // twice over. Three unrelated facts -- an ERP fact, a Nextcloud fact and a
    // build string -- shared one dot-separated run in one colour, so they read
    // as a single sentence. And it led with a painted DISC, which is the
    // presence token: the sidebar header a few hundred px to the left draws an
    // identical green disc + green word to mean the user's OWN presence, so
    // the same mark meant two different things on one screen.
    //
    // The rest of the app had already solved this and the header was the one
    // surface that had not adopted either answer. SidebarPainter marks shift
    // with a rounded SQUARE bottom-left and presence with a circle
    // bottom-right -- "position and shape carry the distinction, not hue".
    // PersonCardPopup wraps the same fact in an outlined pill, because as
    // plain text at the same size the two melted into one paragraph. CallStage
    // gives it its own line so it is not read as part of the call's state.
    // This takes both: the card's pill container, with the sidebar's square
    // marker instead of the presence-shaped disc.
    //
    // Row assignment is the substance of the fix: the name row answers "who is
    // this and are they working", the status row answers "are they reachable",
    // and nothing crosses between them.
    QString shiftText;        // what is shown: the words, with "until HH:MM" when a break has an end
    QString shiftTextShort;   // the words alone: what is tried when the longer text leaves the name too little
    QColor  shiftColor = m_theme.online;
    if (m_conversationType == 1 && m_shiftStatus
        && !m_conversationUserId.isEmpty()) {
        const talq::ShiftState st = m_shiftStatus->stateFor(m_conversationUserId);
        if (talq::shiftStateIsDrawable(st)) {
            shiftText = m_shiftStatus->labelFor(m_conversationUserId);
            if (shiftText.isEmpty()) {
                // The server owns the wording, but a server that sends a state
                // and no label must not produce a blank chip.
                switch (st) {
                case talq::ShiftState::OnShift:  shiftText = tr("Working");  break;
                case talq::ShiftState::OnBreak:  shiftText = tr("On break");  break;
                case talq::ShiftState::OffShift: shiftText = tr("Outside hours"); break;
                case talq::ShiftState::OutOfOffice: shiftText = tr("OOO"); break;
                case talq::ShiftState::Unknown:  break;
                }
            }
            shiftTextShort = shiftText;
            shiftText = m_shiftStatus->withBreakEnd(m_conversationUserId, shiftText);
            shiftColor = shiftStateColor(m_theme, st);
            // Deliberately does NOT set hasSubtitle: the pill lives on the
            // name row, so a shift state alone must not manufacture an empty
            // status row under the name.
        }
    }

    // Pill geometry, needed before the title is elided so the name can give up
    // exactly the width the pill takes and no more.
    QFont pillFont = m_theme.bodyFont();
    pillFont.setPixelSize(m_theme.fontSizeTiny);
    pillFont.setWeight(QFont::DemiBold);
    const QFontMetrics pillFM(pillFont);
    const qreal pillH    = pillFM.height() + 6.0;
    const qreal pillMark = qMax<qreal>(7.0, pillH * 0.34);   // rounded square
    // Left inset the marker is centred in, mirroring ShiftChipLabel's kDiscZone.
    const qreal pillLead = pillMark + 12.0;
    auto pillWidthFor = [&](const QString &t) {
        return t.isEmpty() ? 0.0 : pillLead + pillFM.horizontalAdvance(t) + 11.0;
    };
    const qreal pillGap  = 10.0;

    // The NAME wins. A pill that squeezed the name down to a stub would trade
    // the question people actually open a chat to answer for a secondary one,
    // so below this floor the pill is simply not drawn. A break's "until
    // HH:MM" is the first thing to go: the shorter words are tried before the
    // pill is dropped altogether.
    static constexpr qreal kMinTitleW = 72.0;
    qreal pillW = pillWidthFor(shiftText);
    if (pillW > 0.0 && (textW - pillW - pillGap) < kMinTitleW && shiftTextShort != shiftText) {
        shiftText = shiftTextShort;
        pillW = pillWidthFor(shiftText);
    }
    const bool drawPill = pillW > 0.0 && (textW - pillW - pillGap) >= kMinTitleW;
    const qreal titleW  = drawPill ? textW - pillW - pillGap : textW;

    // Paints the pill to the right of the name, vertically centred on the name
    // row. Shared by the two-line and single-line branches below.
    auto paintShiftPill = [&](qreal left, qreal rowTop, qreal rowH) {
        if (!drawPill)
            return;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);

        const QRectF pill(left, rowTop + (rowH - pillH) / 2.0, pillW, pillH);
        // Outline, never a fill: the header keeps at most one loud thing, and
        // an outlined pill leaves the label's ink textPrimary-on-bgPrimary --
        // a pair theme-conformance-test already scores in all four themes.
        painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(shiftColor, 1.0));
        painter->drawRoundedRect(pill.adjusted(0.5, 0.5, -0.5, -0.5),
                                 pill.height() / 2.0, pill.height() / 2.0);

        // A rounded SQUARE, matching SidebarPainter's shift marker. The circle
        // belongs to presence and must not appear here -- which means the
        // corner radius is load-bearing, not taste: the sidebar's marker is
        // 10px with a 2.5px radius, and anything above that quarter-of-a-side
        // ratio rounds a marker this small back into the very disc it exists
        // to not be.
        painter->setPen(Qt::NoPen);
        painter->setBrush(shiftColor);
        const qreal markR = pillMark * 0.25;
        painter->drawRoundedRect(
            QRectF(pill.left() + 8.0, pill.center().y() - pillMark / 2.0,
                   pillMark, pillMark), markR, markR);

        painter->setBrush(Qt::NoBrush);
        painter->setFont(pillFont);
        painter->setPen(m_theme.textPrimary);
        painter->drawText(
            QRectF(pill.left() + pillLead, pill.top(),
                   pill.width() - pillLead, pill.height()),
            Qt::AlignLeft | Qt::AlignVCenter, shiftText);
        painter->restore();
    };

    if (hasSubtitle) {
        // Two-line layout: title at ~1/3 height, subtitle below
        qreal titleH = titleFM.height();
        qreal subtitleFontSize = m_theme.fontSizeTiny;
        QFont subFont;
        subFont.setPixelSize(subtitleFontSize);
        subFont.setItalic(subtitleItalic);
        QFontMetrics subFM(subFont);
        qreal subH = subFM.height();
        qreal totalH = titleH + subH + 1;
        qreal topY = (h - totalH) / 2.0;

        // Title
        QColor titleColor = m_conversationName.isEmpty() ? m_theme.textMuted : m_theme.textPrimary;
        QString elidedTitle = titleFM.elidedText(titleText, Qt::ElideRight, static_cast<int>(titleW));
        m_titleRect = QRectF(textLeft, topY, titleW, titleH);
        m_titleElided = (elidedTitle != titleText);
        m_titleFullText = titleText;
        painter->setFont(titleFont);
        painter->setPen(titleColor);
        painter->drawText(m_titleRect, Qt::AlignLeft | Qt::AlignVCenter, elidedTitle);

        // The pill sits against the name's ACTUAL width, not the column's, so
        // it tucks in beside a short name instead of floating off at the far
        // right of the header.
        paintShiftPill(textLeft + qMin<qreal>(titleFM.horizontalAdvance(elidedTitle), titleW)
                           + pillGap,
                       topY, titleH);

        // Subtitle: presence, then the peer's client build. Two runs with two
        // colours -- the state word carries the state colour, the build string
        // is always muted. Presence is elided first; the build string is the
        // less interesting half and simply falls off the end with it.
        const qreal subY = topY + titleH + 1;
        qreal subX = textLeft;
        qreal subAvail = textW;
        painter->setFont(subFont);
        if (subAvail > 0 && !subtitleText.isEmpty()) {
            const qreal runW = qMin<qreal>(subFM.horizontalAdvance(subtitleText), subAvail);
            painter->setPen(subtitleColor);
            painter->drawText(QRectF(subX, subY, runW, subH),
                              Qt::AlignLeft | Qt::AlignVCenter,
                              subFM.elidedText(subtitleText, Qt::ElideRight,
                                               static_cast<int>(runW)));
            subX     += runW;
            subAvail -= runW;
        }
        if (subAvail > 0 && !clientText.isEmpty()) {
            const QString run = subtitleText.isEmpty()
                                    ? clientText
                                    : QStringLiteral(" · ") + clientText;
            painter->setPen(m_theme.textMuted);
            painter->drawText(QRectF(subX, subY, subAvail, subH),
                              Qt::AlignLeft | Qt::AlignVCenter,
                              subFM.elidedText(run, Qt::ElideRight,
                                               static_cast<int>(subAvail)));
        }
    } else {
        // Single line: centered vertically. The pill still belongs here -- a
        // colleague with a known shift state but no presence, no typing and no
        // reported client is exactly the case where the shift answer is the
        // only thing the header has to say.
        QColor titleColor = m_conversationName.isEmpty() ? m_theme.textMuted : m_theme.textPrimary;
        QString elidedTitle = titleFM.elidedText(titleText, Qt::ElideRight, static_cast<int>(titleW));
        m_titleRect = QRectF(textLeft, 0, titleW, h);
        m_titleElided = (elidedTitle != titleText);
        m_titleFullText = titleText;
        painter->setFont(titleFont);
        painter->setPen(titleColor);
        painter->drawText(m_titleRect, Qt::AlignLeft | Qt::AlignVCenter, elidedTitle);

        paintShiftPill(textLeft + qMin<qreal>(titleFM.horizontalAdvance(elidedTitle), titleW)
                           + pillGap,
                       0, h);
    }
}

// ═══════════════════════════════════════════════════════
// Painting helpers
// ═══════════════════════════════════════════════════════

// Shared rounded-pill background for every action button. Three calm states
// in the warm ladder, accent kept as the single signal (it only appears on
// the glyph when pressed, never as a loud fill):
//   idle    -> nothing painted (the header stays quiet)
//   hover   -> soft bgHover wash
//   pressed -> slightly deeper bgSelected wash + faint divider hairline
// The chrome is a ButtonChrome-sized pill centred inside the (larger) hit
// rect, so every button has an identical compact footprint regardless of
// whether its hit target is 30 or 34 px.
void HeaderPainter::paintButtonChrome(QPainter *p, const QRectF &rect,
                                      bool hovered, bool pressed)
{
    if (!hovered && !pressed)
        return;

    const qreal d = ButtonChrome;
    QRectF pill(rect.center().x() - d / 2.0, rect.center().y() - d / 2.0, d, d);

    p->setPen(Qt::NoPen);
    p->setBrush(pressed ? m_theme.bgSelected : m_theme.bgHover);
    p->drawRoundedRect(pill, PainterTheme::radiusSmall, PainterTheme::radiusSmall);

    if (pressed) {
        // A whisper-thin border on press: confirms the click without a loud
        // colour change. Inset by half a pixel so the 1px stroke stays crisp.
        p->setBrush(Qt::NoBrush);
        p->setPen(QPen(m_theme.divider, 1.0));
        p->drawRoundedRect(pill.adjusted(0.5, 0.5, -0.5, -0.5),
                           PainterTheme::radiusSmall, PainterTheme::radiusSmall);
    }
}

void HeaderPainter::paintJoinCallPill(QPainter *p, const QRectF &rect, const QString &label,
                                      const QFont &font, bool hovered, bool pressed)
{
    // The success green, the colour of the audio button's pressed glyph: calls
    // are green in the header. The fill is the same in every state, so its ink
    // is one pair to keep readable: inkOn() picks whichever of the theme's inks
    // reads best on it. Hover rings the pill in its own colour; pressed sinks
    // it by a pixel.
    const qreal d = ButtonChrome;
    const QRectF pill(rect.left(), rect.center().y() - d / 2.0, rect.width(), d);
    p->save();
    p->setPen(Qt::NoPen);
    if (hovered && !pressed) {
        QColor halo = m_theme.success;
        halo.setAlphaF(0.45);
        p->setBrush(halo);
        const QRectF ring = pill.adjusted(-2, -2, 2, 2);
        p->drawRoundedRect(ring, ring.height() / 2.0, ring.height() / 2.0);
    }
    const QRectF body = pressed ? pill.adjusted(1, 1, -1, -1) : pill;
    p->setBrush(m_theme.success);
    p->drawRoundedRect(body, body.height() / 2.0, body.height() / 2.0);

    // Laid out as paintEvent measured it: 10 | glyph 14 | 6 | text | 12.
    const QColor ink = m_theme.inkOn(m_theme.success);
    constexpr qreal kGlyph = 14;
    VectorIcons::draw(*p, QStringLiteral("call"),
                      QRectF(pill.left() + 10, pill.center().y() - kGlyph / 2.0, kGlyph, kGlyph),
                      ink);
    p->setPen(ink);
    p->setFont(font);
    const qreal textX = pill.left() + 10 + kGlyph + 6;
    p->drawText(QRectF(textX, pill.top(), pill.right() - 12 - textX, pill.height()),
                Qt::AlignLeft | Qt::AlignVCenter, label);
    p->restore();
}

void HeaderPainter::paintBackButton(QPainter *p, const QRectF &rect,
                                    bool hovered, bool pressed)
{
    paintButtonChrome(p, rect, hovered, pressed);

    // The chevron is the only place accent is allowed to read, and only
    // while the button is engaged: calm at rest, the one signal on intent.
    const QColor stroke = (hovered || pressed) ? m_theme.accent
                                               : m_theme.textSecondary;
    p->setPen(QPen(stroke, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p->setBrush(Qt::NoBrush);
    qreal cx = rect.center().x();
    qreal cy = rect.center().y();
    qreal arrowW = 7;
    qreal arrowH = 10;
    // Left-pointing chevron
    QPointF pts[3] = {
        QPointF(cx - arrowW / 2, cy),
        QPointF(cx + arrowW / 2, cy - arrowH / 2),
        QPointF(cx + arrowW / 2, cy + arrowH / 2)
    };
    p->drawLine(pts[1], pts[0]);
    p->drawLine(pts[0], pts[2]);
}

void HeaderPainter::paintCallButton(QPainter *p, const QRectF &rect, const QColor &accentColor,
                                     const QString &icon, bool hovered, bool pressed,
                                     const QColor &restColor)
{
    paintButtonChrome(p, rect, hovered, pressed);

    // Calm at rest (secondary ink, or `restColor` when the button has news to
    // show), the button's own accent only on intent. Pressed reads one notch
    // brighter than hover so the click registers.
    QColor drawColor = restColor.isValid() ? restColor : m_theme.textSecondary;
    if (pressed)      drawColor = accentColor;
    else if (hovered) drawColor = m_theme.textPrimary;
    const QPointF c = rect.center();

    // Phone and video are drawn as geometric paths so they can't fall back
    // to a missing-glyph box on systems that lack the expected Fluent/MDL2
    // codepoint. Other icons (search, bell, info) use the font path — those
    // are common enough to render reliably everywhere we ship.
    // Phone + video rendered from Feather-style SVGs with viewBoxes already
    // trimmed to their content bounds, so neither has empty padding inside
    // the rendered rect. Tinted + cached per color.
    //   phone: content lives in roughly (2,2)–(22,22) of the 24x24 original
    //   video: content lives in (1,5)–(23,19) of the 24x24 original
    // Both rendered at 18x18 with "preserve aspect but crop empty padding"
    // behaviour — the video path is wider than tall, so for visual parity
    // with the square phone we render it centred in an 18-tall band.
    auto renderTintedSvg = [&](const QByteArray &inlineFallback,
                                const char *resourcePath,
                                QHash<QString, QByteArray> *cache,
                                qreal targetH) {
        const QString colorKey = drawColor.name(QColor::HexRgb);
        auto it = cache->find(colorKey);
        if (it == cache->end()) {
            QByteArray data = inlineFallback;
            if (resourcePath) {
                QFile f(QString::fromLatin1(resourcePath));
                if (f.open(QIODevice::ReadOnly)) data = f.readAll();
            }
            data.replace("#e0e0e0", colorKey.toUtf8());
            it = cache->insert(colorKey, data);
        }
        QSvgRenderer svg(it.value());
        const QSizeF vb = svg.viewBoxF().size();
        const qreal aspect = vb.isEmpty() ? 1.0 : vb.width() / vb.height();
        const qreal h = targetH;
        const qreal w = h * aspect;
        svg.render(p, QRectF(c.x() - w / 2, c.y() - h / 2, w, h));
    };

    // Target visual height for SVG icons. The font glyphs below are
    // pixelSize 18; Segoe Fluent typically renders ~14px of visible glyph
    // inside that, so 16 here ends up reading at the same optical size.
    constexpr qreal kSvgH = 16.0;

    if (icon == QStringLiteral("\uE717")) {
        static QHash<QString, QByteArray> phoneCache;
        // Stroke picked so the rendered stroke-width matches the video
        // icon at the same display height: both land at ~1.4 px on screen.
        static const QByteArray phoneSvg = QByteArrayLiteral(
            "<svg xmlns='http://www.w3.org/2000/svg' viewBox='2 2 20 20' "
            "fill='none' stroke='#e0e0e0' stroke-width='1.75' "
            "stroke-linecap='round' stroke-linejoin='round'>"
            "<path d='M22 16.92v3a2 2 0 0 1-2.18 2 19.79 19.79 0 0 1-8.63-3.07 "
            "19.5 19.5 0 0 1-6-6 19.79 19.79 0 0 1-3.07-8.67A2 2 0 0 1 4.11 2h3 "
            "a2 2 0 0 1 2 1.72 12.84 12.84 0 0 0 .7 2.81 2 2 0 0 1-.45 2.11L8.09 9.91 "
            "a16 16 0 0 0 6 6l1.27-1.27a2 2 0 0 1 2.11-.45 12.84 12.84 0 0 0 2.81.7 "
            "A2 2 0 0 1 22 16.92z'/></svg>");
        renderTintedSvg(phoneSvg, nullptr, &phoneCache, kSvgH);
        return;
    }
    if (icon == QStringLiteral("\uE714")) {
        static QHash<QString, QByteArray> videoCache;
        // Video's viewBox is taller-relative (14 tall vs phone's 20), so it
        // scales up more at the same display height — stroke-width is
        // reduced to compensate so the rendered stroke matches phone's.
        static const QByteArray videoSvg = QByteArrayLiteral(
            "<svg xmlns='http://www.w3.org/2000/svg' viewBox='1 5 22 14' "
            "fill='none' stroke='#e0e0e0' stroke-width='1.25' "
            "stroke-linecap='round' stroke-linejoin='round'>"
            "<polygon points='23 7 16 12 23 17 23 7'/>"
            "<rect x='1' y='5' width='15' height='14' rx='2' ry='2'/>"
            "</svg>");
        renderTintedSvg(videoSvg, nullptr, &videoCache, kSvgH);
        return;
    }
    if (icon == QStringLiteral("\uE721")) {
        static QHash<QString, QByteArray> searchCache;
        // A cropped SVG like phone and video: the shared VectorIcons magnifier
        // fills only ~70% of its box and read smaller than its neighbours.
        // Stroke 1.6 in an 18-unit box lands at ~1.4 px, as phone and video do.
        static const QByteArray searchSvg = QByteArrayLiteral(
            "<svg xmlns='http://www.w3.org/2000/svg' viewBox='3 3 18 18' "
            "fill='none' stroke='#e0e0e0' stroke-width='1.6' "
            "stroke-linecap='round' stroke-linejoin='round'>"
            "<circle cx='10' cy='10' r='6'/>"
            "<line x1='14.5' y1='14.5' x2='20' y2='20'/></svg>");
        renderTintedSvg(searchSvg, nullptr, &searchCache, kSvgH);
        return;
    }

    // Text glyphs (search, bell, info) via Segoe Fluent / MDL2. Pixel size
    // picked to match the 18 px visual height of the tight SVGs.
    QFont iconFont(QStringLiteral("Segoe Fluent Icons"));
    iconFont.insertSubstitutions(QStringLiteral("Segoe Fluent Icons"),
                                 {QStringLiteral("Segoe MDL2 Assets"),
                                  QStringLiteral("Segoe UI Symbol")});
    iconFont.setPixelSize(18);
    p->setFont(iconFont);
    p->setPen(drawColor);
    p->drawText(rect, Qt::AlignCenter, icon);
}

void HeaderPainter::paintAvatar(QPainter *p, const QRectF &rect)
{
    int size = static_cast<int>(rect.width());
    QImage img = fetchAvatar();
    // A group chat is a rounded square, a person a circle (core/
    // ConversationKind.h, the one predicate). Picture and letter fallback must
    // agree, or the shape would jump when the download lands.
    const bool groupShape = talq::isGroupConversation(m_conversationType);

    if (!img.isNull()) {
        if (img.width() != size)
            img = img.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        p->drawImage(rect, img);
    } else {
        // Fallback: coloured shape with initial
        QColor bgColor = PainterTheme::authorColor(
            m_conversationUserId.isEmpty() ? m_conversationName : m_conversationUserId);
        p->setPen(Qt::NoPen);
        p->setBrush(bgColor);
        if (groupShape)   // same integer radius as the cropped picture below
            p->drawRoundedRect(rect, size / 4, size / 4);
        else
            p->drawEllipse(rect);

        QChar initial = m_conversationName.isEmpty() ? QChar('?') : m_conversationName.at(0).toUpper();
        QFont initFont;
        initFont.setPixelSize(size / 2);
        initFont.setWeight(QFont::DemiBold);
        p->setPen(m_theme.inkOn(bgColor));   // No-Gray: ink scored against the actual fill
        p->setFont(initFont);
        p->drawText(rect, Qt::AlignCenter, QString(initial));
    }
}

// ═══════════════════════════════════════════════════════
// Avatar loading
// ═══════════════════════════════════════════════════════

// Avatar cache freshness. No HTTP cache exists, so the server always returns the
// current avatar; re-fetch once the cached copy is due. The rules live in
// core/AvatarFetchPolicy.h, shared with the sidebar and the chat bubbles.
QImage HeaderPainter::fetchAvatar()
{
    // Looked up under the conversation that is open NOW (its shape and what its
    // picture is downloaded from, avatarKey()), so an entry for another chat or
    // masked for the other shape can never be returned. Empty = nothing to fetch.
    const QString key = avatarKey();
    if (key.isEmpty())
        return QImage();

    auto it = m_avatarCache.find(key);
    if (it != m_avatarCache.end()) {
        if (talq::avatarfetch::due(it.value().isNull(), m_avatarFetchedMs.value(key, 0),
                                   QDateTime::currentMSecsSinceEpoch()))
            requestAvatar();   // refresh in background; keep showing this one
        return it.value();
    }

    requestAvatar();
    return QImage();
}

void HeaderPainter::requestAvatar()
{
    const qint64 started = QDateTime::currentMSecsSinceEpoch();
    // The address, the shape and the key are all fixed HERE, from the
    // conversation this request is for, and the reply handler uses these
    // captured values: it must not read any m_conversation* member, because the
    // reply can land after the user has opened another chat, and a picture
    // stored under the new chat's key (or masked with its shape) would be the
    // old chat's.
    const QString userId = m_conversationUserId;
    const QString token = m_conversationToken;
    const bool person = talq::avatarfetch::isPersonPicture(m_conversationType, userId);
    const bool groupShape = talq::isGroupConversation(m_conversationType);
    const QString key = avatarKey();
    if (key.isEmpty())
        return;
    // A download in flight is not doubled, but the marker is believed for a minute
    // only: one that never finishes must not block every later refresh.
    const auto pending = m_avatarPending.constFind(key);
    if (!talq::avatarfetch::mayStart(pending != m_avatarPending.constEnd(),
                                     pending != m_avatarPending.constEnd() ? pending.value() : 0,
                                     started))
        return;
    // Between two accounts there is nobody to ask as; the failure would be remembered for a minute.
    if (!m_api || !m_api->isAuthenticated())
        return;

    m_avatarPending.insert(key, started);

    // A person's picture for a 1:1, the room's for everything else: the same
    // rule the key was made by (avatarfetch::isPersonPicture).
    QString url;
    if (person) {
        url = QStringLiteral("/index.php/avatar/") + userId + QStringLiteral("/64");
    } else {
        // Cache-buster: a hardcoded ?v=1 never changes, so any HTTP cache in the
        // path (reverse proxy / Nextcloud) keeps serving the OLD room avatar even
        // after it's changed. Stamp a fresh value so each fetch bypasses caches and
        // returns the CURRENT avatar (paired with invalidateAvatars() on roomChanged).
        url = QStringLiteral("/ocs/v2.php/apps/spreed/api/v1/room/") +
              token + QStringLiteral("/avatar?v=")
              + QString::number(QDateTime::currentSecsSinceEpoch());
    }

    // With a transfer timeout: a stalled download errors out instead of hanging.
    QNetworkReply *reply = m_api->getAbsoluteUrl(url, talq::avatarfetch::kTransferTimeoutMs);

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, key, groupShape, started]() {
        reply->deleteLater();
        // Only the download that owns the marker releases it.
        // One without a marker, or with a newer one's, is of no use any more (forgetAvatars).
        if (m_avatarPending.value(key, -1) != started)
            return;
        m_avatarPending.remove(key);
        const qint64 done = QDateTime::currentMSecsSinceEpoch();

        // A failed refresh never blanks a picture we already hold; it is asked for
        // again soon (AvatarFetchPolicy.h).
        const auto failed = [this, key, done]() {
            const auto held = m_avatarCache.constFind(key);
            const bool hadImage = held != m_avatarCache.constEnd() && !held.value().isNull();
            m_avatarFetchedMs[key] = talq::avatarfetch::failedStampMs(hadImage, done);
            if (!hadImage)
                m_avatarCache[key] = QImage();
        };

        if (reply->error() != QNetworkReply::NoError) {
            failed();
            return;
        }

        QByteArray data = reply->readAll();
        QImage img;
        if (!img.loadFromData(data)) {
            failed();
            return;
        }

        m_avatarFetchedMs[key] = done;
        // Radius = a quarter of the side, the house idiom (and what the letter
        // fallback in paintAvatar draws).
        m_avatarCache[key] = groupShape
            ? PainterTheme::cropToRoundedSquare(img, AvatarSize, AvatarSize / 4)
            : PainterTheme::cropToCircle(img, AvatarSize);
        qInfo().nospace() << "HeaderPainter: avatar fetched key=" << key
                          << " shape=" << (groupShape ? "rounded-square" : "circle")
                          << " bytes=" << data.size();
        update();
    });
}

// ═══════════════════════════════════════════════════════
// Input handling
// ═══════════════════════════════════════════════════════

int HeaderPainter::buttonAtPos(const QPointF &pos) const
{
    if (m_backBtnRect.isValid() && m_backBtnRect.contains(pos)) return 1;
    if (m_audioCallRect.isValid() && m_audioCallRect.contains(pos)) return 2;
    if (m_videoCallRect.isValid() && m_videoCallRect.contains(pos)) return 3;
    if (m_searchBtnRect.isValid() && m_searchBtnRect.contains(pos)) return 4;
    if (m_remindersBtnRect.isValid() && m_remindersBtnRect.contains(pos)) return 5;
    if (m_infoBtnRect.isValid() && m_infoBtnRect.contains(pos)) return 6;
    if (m_topicBtnRect.isValid() && m_topicBtnRect.contains(pos)) return 8;
    if (m_avatarRect.isValid() && m_avatarRect.contains(pos)) return 7;
    return -1;
}

QRectF HeaderPainter::buttonRect(int id) const
{
    switch (id) {
    case 1: return m_backBtnRect;
    case 2: return m_audioCallRect;
    case 3: return m_videoCallRect;
    case 4: return m_searchBtnRect;
    case 5: return m_remindersBtnRect;
    case 6: return m_infoBtnRect;
    case 7: return m_avatarRect;
    case 8: return m_topicBtnRect;
    default: return QRectF();
    }
}

QString HeaderPainter::tooltipFor(int id) const
{
    switch (id) {
    case 0: return tr("Expand sidebar");
    case 1: return tr("Back");
    case 2: return m_callInProgress ? tr("Join the call in progress") : tr("Audio call");
    case 3: return m_callInProgress ? tr("Join with video") : tr("Video call");
    case 4: return tr("Search in conversation");
    case 5: return tr("Upcoming reminders");
    case 6: return tr("Conversation info");
    case 7: return tr("View picture");
    case 8: return tr("New topic");
    default: return QString();
    }
}

// Anchor the tooltip to the actual button, not the cursor. We pass the
// button's hit rect (in this widget's coordinates) as the 4th argument to
// QToolTip::showText: Qt keeps the tip visible while the cursor stays inside
// that rect and auto-hides it the moment the cursor leaves, which kills the
// old "stale tip stuck offscreen / jittering with the mouse" behaviour. The
// anchor point is the button's bottom-centre mapped to global coords, so the
// tip consistently sits just under the button it describes.
void HeaderPainter::showTooltipFor(int id)
{
    const QString tip = tooltipFor(id);
    const QRectF r = buttonRect(id);
    if (tip.isEmpty() || !r.isValid()) {
        QToolTip::hideText();
        return;
    }
    const QRect rLocal = r.toRect();
    const QPoint anchor = mapToGlobal(QPoint(rLocal.center().x(), rLocal.bottom()));
    QToolTip::showText(anchor, tip, this, rLocal);
}

void HeaderPainter::setOffersTopic(bool on)
{
    if (m_offersTopic == on) return;
    m_offersTopic = on;
    update();
}

void HeaderPainter::clearHoverState()
{
    bool changed = false;
    if (m_hoveredButton != -1) { m_hoveredButton = -1; changed = true; }
    if (m_pressedButton != -1) { m_pressedButton = -1; changed = true; }
    if (changed) {
        setCursor(QCursor(Qt::ArrowCursor));
        update();
    }
    // Always drop any visible tip so it can never linger over the chat.
    QToolTip::hideText();
}

void HeaderPainter::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        int btn = buttonAtPos(event->position());
        if (btn != m_pressedButton) {
            m_pressedButton = btn;
            update();
        }
    }
    event->accept();
}

void HeaderPainter::mouseReleaseEvent(QMouseEvent *event)
{
    const int armed = m_pressedButton;
    if (m_pressedButton != -1) {
        m_pressedButton = -1;
        update();
    }

    if (event->button() != Qt::LeftButton) { event->accept(); return; }

    // Only fire if the release lands on the same button that was pressed
    // (press-and-drag-off cancels, like every other button in the app).
    int btn = buttonAtPos(event->position());
    if (btn != armed || btn < 0) { event->accept(); return; }

    switch (btn) {
    case 1: emit backClicked(); break;
    case 2: emit audioCallClicked(); break;
    case 3: emit videoCallClicked(); break;
    case 4: emit searchRequested(); break;
    case 5: emit remindersRequested(); break;
    case 6: emit infoRequested(); break;
    case 8: emit newTopicRequested(); break;
    case 7: emit pictureRequested(m_conversationType, m_conversationUserId,
                                  m_conversationToken, m_conversationName); break;
    default: break;
    }
    event->accept();
}

bool HeaderPainter::event(QEvent *e)
{
    if (e->type() == QEvent::ToolTip) {
        // Separate from the HoverMove-driven per-button tooltip system below
        // (that one only re-anchors on a button-hover EDGE, i.e. btn changing,
        // so it can't drive a continuous "hovering the title" tooltip). Only
        // acts when the cursor isn't over a button at all, so it never fights
        // showTooltipFor()'s already-anchored button tip.
        auto *he = static_cast<QHelpEvent *>(e);
        if (buttonAtPos(he->pos()) < 0 && m_titleElided && m_titleRect.contains(he->pos())) {
            // The conversation name comes from the server and a tooltip is rich text.
            QToolTip::showText(he->globalPos(), talq::plainTooltipHtml(m_titleFullText), this);
            return true;
        }
        return true;
    }
    if (e->type() == QEvent::HoverMove) {
        auto *he = static_cast<QHoverEvent *>(e);
        int btn = buttonAtPos(he->position());
        if (btn != m_hoveredButton) {
            m_hoveredButton = btn;
            setCursor(QCursor(btn >= 0 ? Qt::PointingHandCursor
                                       : Qt::ArrowCursor));
            update();

            // Re-anchor the tip to the new button (or clear it when the
            // cursor is over the header but not on any button).
            if (btn >= 0)
                showTooltipFor(btn);
            else
                QToolTip::hideText();
        }
        return true;
    }
    if (e->type() == QEvent::HoverLeave) {
        // Cursor left the header entirely: drop hover, pressed and tooltip
        // so nothing stale survives onto the chat surface.
        clearHoverState();
        return true;
    }
    return QWidget::event(e);
}
