#pragma once

#include <QWidget>
#include <QImage>
#include <QSet>
#include "PainterTheme.h"

class ApiClient;
class QNetworkReply;
class SignalingClient;
class ShiftStatusService;

/**
 * QWidget that renders the chat header bar via QPainter.
 */
class HeaderPainter : public QWidget
{
    Q_OBJECT

public:
    explicit HeaderPainter(QWidget *parent = nullptr);

    // ── Accessors ──
    QString conversationName() const { return m_conversationName; }
    void setConversationName(const QString &v);

    QString conversationUserId() const { return m_conversationUserId; }
    void setConversationUserId(const QString &v);
    // A picture the chat list already holds for the conversation just opened, and
    // when the list fetched it (0 = never, or marked stale by a window activation).
    // It is stored under the key of the header's CURRENT type, user id and token, so
    // call it after all three are set. It is taken only when the header holds no
    // picture under that key or an older one, and keeps the list's stamp, so a
    // stale picture is still refreshed on time.
    void setAvatarImage(const QImage &img, qint64 fetchedMs);

    int conversationType() const { return m_conversationType; }
    void setConversationType(int v);

    // Mark the header avatar stale so the next paint re-fetches it (keeps the
    // current image until the new one loads). Called on window focus so a
    // changed avatar shows up without a restart.
    void invalidateAvatars() { m_avatarFetchedMs.clear(); update(); }
    // Another account: a user name there can be somebody else's. An answer still on its way finds its marker gone.
    void forgetAvatars() { m_avatarCache.clear(); m_avatarPending.clear(); invalidateAvatars(); }

    QString peerStatus() const { return m_peerStatus; }
    void setPeerStatus(const QString &state, const QString &message, const QString &icon);

    int activeThreadId() const { return m_activeThreadId; }
    void setActiveThreadId(int v);

    QString activeThreadTitle() const { return m_activeThreadTitle; }
    void setActiveThreadTitle(const QString &v);

    int activeThreadColor() const { return m_activeThreadColor; }
    void setActiveThreadColor(int v);

    bool isInTopicMode() const { return m_isInTopicMode; }
    void setIsInTopicMode(bool v);


    QString conversationToken() const { return m_conversationToken; }
    void setConversationToken(const QString &v);

    int messageCount() const { return m_messageCount; }
    void setMessageCount(int v);

    bool loading() const { return m_loading; }
    void setLoading(bool v);

    QString typingUser() const { return m_typingUser; }
    void setTypingUser(const QString &v);

    bool isTyping() const { return m_isTyping; }
    void setIsTyping(bool v);

    int callState() const { return m_callState; }
    void setCallState(int v);

    int callDuration() const { return m_callDuration; }
    void setCallDuration(int v);

    bool callsAvailable() const { return m_callsAvailable; }
    void setCallsAvailable(bool v);

    // A call is running in this conversation (anyone's). While this app is in
    // no call, the audio call button becomes a "Join call" pill, with how long
    // the call has run when `startedSecs` (unix seconds; 0 = unknown) is known.
    bool callInProgress() const { return m_callInProgress; }
    void setCallInProgress(bool running, qint64 startedSecs);

    QString callsUnavailableReason() const { return m_callsUnavailableReason; }
    void setCallsUnavailableReason(const QString &v);

    bool darkMode() const { return m_darkMode; }
    void setDarkMode(bool v);
    void setTheme(PainterTheme::Theme t);

    void setApi(ApiClient *api);
    void setSignaling(SignalingClient *signaling);
    // Optional. Absent (or unpaired) simply means no shift chip is drawn --
    // the header keeps rendering presence exactly as it does today.
    void setShiftStatus(ShiftStatusService *shiftStatus);

    // The chat has no topics yet: the way to its first one is here, not in a bar of its own.
    void setOffersTopic(bool on);

signals:
    void backClicked();
    void audioCallClicked();
    void videoCallClicked();
    void searchRequested();
    void remindersRequested();
    void infoRequested();
    void newTopicRequested();
    // The conversation's picture was clicked. Carries what the owner needs to name
    // it: a one-to-one chat (type 1) is the peer's picture, anything else is the
    // room's, by token.
    void pictureRequested(int conversationType, const QString &userId,
                          const QString &token, const QString &name);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    bool event(QEvent *event) override;

private:
    // ── Layout constants ──
    static constexpr int HeaderHeight = 54;
    static constexpr int AvatarSize = 30;
    static constexpr int ButtonSize = 34;
    // Visual chrome (rounded pill) painted inside the 34px hit target, so
    // every action button has the same compact, consistent footprint.
    static constexpr int ButtonChrome = 30;
    static constexpr int TopicDotSize = 10;

    // ── Hit-test rectangles (set during paint) ──
    QRectF m_backBtnRect;
    QRectF m_audioCallRect;
    QRectF m_videoCallRect;
    QRectF m_searchBtnRect;
    QRectF m_remindersBtnRect;
    QRectF m_infoBtnRect;
    QRectF m_topicBtnRect;
    bool   m_offersTopic = false;
    QRectF m_avatarRect;         // the conversation's picture (button id 7: opens it large)
    // Title-label geometry as last painted (set in the same place as the
    // elide, read back in HoverMove below the buttonAtPos check) so a long
    // conversation title elided to fit the header gets a tooltip the same
    // way SidebarPainter/ThreadsPainter's row titles do.
    QRectF m_titleRect;
    QString m_titleFullText;
    bool m_titleElided = false;
    int m_hoveredButton = -1;   // 0=expand, 1=back, 2=audio, 3=video, 4=search, 5=reminders, 6=info
    int m_pressedButton = -1;   // armed button between press and release (same ids)

    int buttonAtPos(const QPointF &pos) const;
    QRectF buttonRect(int id) const;          // hit-test rect for a button id
    QString tooltipFor(int id) const;         // user-facing label for a button id
    void showTooltipFor(int id);              // anchor a tooltip under the button
    void clearHoverState();                   // drop hover + pressed + tooltip

    // ── Avatar loading ──
    QImage fetchAvatar();
    void requestAvatar();
    // The key of every avatar map below (cache, pending, fetched-at) for the
    // conversation open NOW: talq::avatarfetch::headerCacheKey(type, user id,
    // token). It names the shape the pixels were masked with and what was
    // downloaded: a person by user id, a room by TOKEN. A room used to be named
    // by its NAME (a group's "user id" is ActorIdRole, which is
    // Conversation::name), so two group chats with the same name shared one
    // picture: open one, then the other, and the second showed the first's.
    QString avatarKey() const;
    QHash<QString, QImage> m_avatarCache;
    // key -> when the download in flight for it began (believed only for
    // talq::avatarfetch::kPendingGiveUpMs; see core/AvatarFetchPolicy.h).
    QHash<QString, qint64> m_avatarPending;
    QHash<QString, qint64> m_avatarFetchedMs; // key -> last fetch epoch-ms (TTL)

    // ── Painting helpers ──
    // Shared rounded-pill background for every action button (hover/pressed).
    void paintButtonChrome(QPainter *p, const QRectF &rect,
                           bool hovered, bool pressed);
    void paintBackButton(QPainter *p, const QRectF &rect,
                         bool hovered, bool pressed);
    // `restColor`: the glyph's ink at rest when valid (else the calm secondary ink).
    void paintCallButton(QPainter *p, const QRectF &rect, const QColor &accentColor,
                         const QString &icon, bool hovered, bool pressed,
                         const QColor &restColor = QColor());
    // The "Join call" pill drawn in the audio button's place (same id, 2) while
    // a call runs here; `rect` is its hit rect, `font` the one it was measured in.
    void paintJoinCallPill(QPainter *p, const QRectF &rect, const QString &label,
                           const QFont &font, bool hovered, bool pressed);
    void paintAvatar(QPainter *p, const QRectF &rect);

    // ── State ──
    QString m_conversationName;
    QString m_conversationUserId;
    int m_conversationType = 0;
    QString m_peerStatus;
    QString m_peerStatusMessage;
    QString m_peerStatusIcon;
    int m_activeThreadId = 0;
    QString m_activeThreadTitle;
    int m_activeThreadColor = 0;
    bool m_isInTopicMode = false;
    QString m_conversationToken;
    int m_messageCount = 0;
    bool m_loading = false;
    // Browser/messenger-style indeterminate loading LINE along the header's
    // bottom edge while chat history is fetched. Gated by a short delay so a
    // fast cache-only open never flashes it; a bright segment sweeps across.
    bool   m_lineVisible  = false;
    qreal  m_loadingPhase = 0.0;
    class QTimer *m_loadingDelayTimer = nullptr;
    class QTimer *m_loadingAnimTimer  = nullptr;
    void paintLoadingLine(QPainter *p);
    QString m_typingUser;
    bool m_isTyping = false;
    int m_callState = 0;
    int m_callDuration = 0;
    bool m_callsAvailable = true;
    QString m_callsUnavailableReason;
    bool m_callInProgress = false;
    qint64 m_callStartedSecs = 0;           // unix seconds; 0 = unknown
    class QTimer *m_callClock = nullptr;    // repaints the pill's elapsed time each second
    bool m_darkMode = true;
    PainterTheme::Theme m_themeId = PainterTheme::Theme::Vivid;

    ApiClient *m_api = nullptr;
    SignalingClient *m_signaling = nullptr;
    ShiftStatusService *m_shiftStatus = nullptr;
    PainterTheme m_theme;
};
