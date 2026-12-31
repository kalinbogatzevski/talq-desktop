#pragma once

#include <QWidget>
#include <QVector>
#include <QHash>
#include <QImage>
#include <QPixmap>
#include <QSet>
#include <QFont>
#include "MessageLayout.h"
#include "PainterTheme.h"
#include "painter/ChatPattern.h"
#include "painter/ReactionLayout.h"
#include "core/ReactionWhoLogic.h"
#include "painter/JumpToBottomLogic.h"
#include "painter/CodeCopyLogic.h"
#include "painter/CodeScrollLogic.h"
#include "painter/ClickFocusGuard.h"
#include "core/AlbumLogic.h"
#include "core/VoiceTranscriptService.h"
#include "core/VoiceWaveform.h"
#include "core/PlayedVoiceStore.h"

class AudioPlayer;
class PollCardService;

/**
 * Character-level text selection state, spanning one or more messages.
 * Anchor = where the mouse was pressed. Active = where the mouse is now.
 */
struct TextSelection {
    int anchorLayoutIdx = -1;
    int anchorCursorPos = 0;
    int activeLayoutIdx = -1;
    int activeCursorPos = 0;
    bool active = false;

    bool hasSelection() const {
        return active && !(anchorLayoutIdx == activeLayoutIdx
                           && anchorCursorPos == activeCursorPos);
    }
    void clear() {
        anchorLayoutIdx = activeLayoutIdx = -1;
        anchorCursorPos = activeCursorPos = 0;
        active = false;
    }

    struct Range { int startIdx, startPos, endIdx, endPos; };
    Range normalized() const {
        if (anchorLayoutIdx < activeLayoutIdx
            || (anchorLayoutIdx == activeLayoutIdx && anchorCursorPos <= activeCursorPos))
            return {anchorLayoutIdx, anchorCursorPos, activeLayoutIdx, activeCursorPos};
        return {activeLayoutIdx, activeCursorPos, anchorLayoutIdx, anchorCursorPos};
    }
};

class MessageListModel;
class SignalingClient;
class QNetworkReply;
class LinkPreviewService;
class ReactionWhoService;

/**
 * QWidget that renders the entire chat message list using QPainter.
 */
class ChatPainter : public QWidget
{
    Q_OBJECT

public:
    // 0.65.3 - whether to show READ status on own messages. Talk's guidance is
    // that the read indicator is reciprocal: a user who has turned off
    // "share my read status" server-side (config.chat.read-privacy = 1) should
    // not be shown other people's either. TalQ both broadcast and displayed it
    // unconditionally before it could read the setting. When false, own
    // messages still show DELIVERED, so the user keeps the confirmation that
    // the message left the client -- only the read distinction is withheld.
    void setShowReadStatus(bool show) { if (m_showReadStatus == show) return;
                                        m_showReadStatus = show; update(); }

    explicit ChatPainter(QWidget *parent = nullptr);

    // Link-preview cards under messages that contain a URL. On by default; the
    // Settings switch turns it off, which also forgets everything fetched.
    void setLinkPreviewsEnabled(bool on);
    bool linkPreviewsEnabled() const;

    // ── Property accessors ──
    void setModel(MessageListModel *model);
    // The one audio player, owned by MainWindow. The painter READS its state to
    // draw the active clip's progress and never drives it -- transport leaves
    // through audioClicked() and comes back as a repaint.
    void setAudioPlayer(AudioPlayer *player);
    MessageListModel *model() const { return m_model; }
    void setSignaling(SignalingClient *signaling);

    QString myUserId() const { return m_myUserId; }
    void setMyUserId(const QString &id);
    VoiceTranscriptService *transcripts() const { return m_transcripts; }
    // The voice cards' loudness bars. MainWindow installs its fetcher (the
    // player's own download and cache) and clears it at sign-out.
    VoiceWaveform *waveforms() const { return m_waveforms; }
    // The account the "not heard yet" marks belong to (talq::accountScopeKey;
    // empty when signed out).
    void setVoiceAccount(const QString &scope);
    void setFederatedRoom(bool federated);

    // The open room's part of "may a task box be ticked" (TaskListLogic.h): can
    // the user post here, and is it Note to self (no edit age limit). Set by
    // MainWindow::applyRoomGuards on every room switch and refresh.
    void setTaskBoxRoom(bool roomAllowsPosting, bool noteToSelf)
    {
        m_taskRoomAllowsPosting = roomAllowsPosting;
        m_taskNoteToSelf = noteToSelf;
    }

    bool darkMode() const { return m_darkMode; }
    void setDarkMode(bool dark);
    void setTheme(PainterTheme::Theme t);

    // The pattern behind the messages (Settings > Chat background). Drops the cached
    // background and repaints; the same value again does nothing.
    ChatPattern::Kind chatPattern() const { return m_chatPattern; }
    void setChatPattern(ChatPattern::Kind k);

    qreal fontScale() const { return m_fontScale; }
    void setFontScale(qreal scale);

    bool atBottom() const;
    qreal scrollY() const { return m_scrollY; }
    void setScrollY(qreal y);

    qreal contentHeight() const { return m_contentHeight; }
    qreal visibleHeight() const { return height(); }

    int hoveredIndex() const { return m_hoveredIndex; }

    void scrollToBottom();
    // bug 1 — pin the view to the bottom across the open-time load/reset storm.
    // Set on conversation open; every rebuildAllLayouts then re-lands at the
    // true bottom (immune to the transient m_scrollY churn from the multiple
    // cache-load/refreshLatest resets), so messages that arrive ~1s after open
    // via the poller are visible without a manual re-open. Auto-cleared by
    // setScrollY the moment a scroll lands off-bottom (i.e. a genuine user
    // scroll-up), so it never traps the user away from history.
    void pinToBottom();
    QString hitTestAt(qreal x, qreal y);
    QVariantMap messageAt(qreal x, qreal y);
    void setHoveredPos(qreal x, qreal y);
    QImage cachedPreview(int fileId) const { return m_previewCache.value(fileId); }
    // Where a video's picture card is, in this widget's coordinates (it may be scrolled out
    // of view), with the radius of its corners. Empty when the message is not laid out, or
    // shows the video as a pill or an album's tile.
    QRectF videoCardRect(int messageId, int fileId, qreal *radius = nullptr) const;
    // The jump-to-bottom button, which floats over the cards; empty when it is not shown.
    QRectF jumpButtonRect() const;
    // Say (trackedCardMoved) whenever that card moves. 0 = no more.
    void trackCard(int messageId, int fileId);
    PollCardService *polls() const { return m_polls; }
    // The pictures of the album (core/AlbumLogic.h) the message `messageId` is in,
    // in order, for the viewer to step through; empty when it is not in one.
    // `position` gets where that message's picture is in the list (-1 when it is
    // not there). By message, never by file id: the same file can be in the chat
    // twice. Videos are left out: the viewer shows pictures only.
    QVector<talq::album::MediaItem> albumPicturesFor(int messageId, int *position = nullptr) const;

    // ── Cache stats (for DebugMonitor) ──
    int avatarCacheCount() const { return m_avatarCache.size(); }
    qint64 avatarCacheBytes() const;
    // Mark every cached avatar stale so the next paint re-fetches it in the
    // background (the old image stays on screen until the new one arrives).
    // Called when the window regains focus so an avatar changed elsewhere
    // shows up without a restart.
    void invalidateAvatars() { m_avatarFetchedMs.clear(); update(); }
    // Another account: user names, file and message numbers are its server's own, so nothing kept by them stays.
    void forgetAccount();
    int previewCacheCount() const { return m_previewCache.size(); }
    qint64 previewCacheBytes() const;
    int layoutCacheCount() const { return m_layoutCache.size(); }
    qint64 layoutCacheBytes() const;

    // ── Selection ──
    bool selectionMode() const { return m_selectionMode; }
    QSet<int> selectedIds() const { return m_selectedIds; }
    void enterSelectionMode(int firstMessageId);
    void exitSelectionMode();
    void toggleMessageSelection(int messageId);
    bool allSelectedOwn() const;
    QVector<QVariantMap> selectedMessages() const;

public slots:
    void setUnreadBoundary(int id);
    void dismissUnreadSeparator();
    void scrollToMessage(int messageId);

signals:
    void atBottomChanged();
    void scrollYChanged();
    void contentHeightChanged();
    void visibleHeightChanged();
    void hoveredIndexChanged();
    void linkActivated(const QString &url);
    // `messageId` is the message the click was on: an album photo opens THAT
    // message's album (albumPicturesFor), whatever else shares the file.
    void fileClicked(int fileId, const QString &mime, const QString &fileName, int messageId);
    // A sticker was clicked: the window shows it large. Its key (core/StickerStore.h).
    void stickerClicked(const QString &key);
    void trackedCardMoved();
    // An audio attachment was clicked. Separate from fileClicked because it is
    // a TRANSPORT gesture, not an open: it carries where along the track the
    // click landed, so the same signal serves play/pause (a hit on the button)
    // and seek (a hit on the progress bar).
    void audioClicked(int fileId, const QString &fileName, double fraction,
                      bool onTrack);
    // The speed chip of a voice card: step 1x -> 1.5x -> 2x -> 1x.
    void audioSpeedClicked();
    // A poll card was clicked; the window opens the voting dialog.
    // The quote block on a reply was clicked: jump to the message it quotes.
    void quotedMessageClicked(int parentMessageId);
    void pollClicked(int pollId);
    void reactionClicked(int messageId, const QString &emoji);
    void replyRequested(int messageId, const QString &author, const QString &text);
    void reactRequested(int messageId, const QPoint &globalPos);
    // A message author's avatar was clicked; the window opens the person card.
    // The anchor is the avatar's global rect, so the card can point at the
    // thing that was clicked rather than at the cursor.
    void avatarClicked(const QString &actorId, const QString &actorName,
                       const QRect &anchorGlobal);
    void contextMenuRequested(const QVariantMap &msgData, const QPoint &globalPos);
    // The warning on an own message that did not send was clicked. tempId is the
    // pending message's negative id; the window offers Retry now / Discard.
    void retryRequested(int tempId, const QPoint &globalPos);
    // A task-list box in an own, still editable message was clicked. `box` is
    // the renderer's number for it and `wasChecked` the state the click saw;
    // the window works out the edited text and sends it.
    void taskBoxToggled(int messageId, int box, bool wasChecked);
    // Every local file of a drop, in the order given (a drop of several used to give one).
    void filesDropped(const QStringList &filePaths);
    void selectionModeChanged(bool active);
    // A right-click while messages are selected: the selection's own actions.
    void selectionContextMenuRequested(const QPoint &globalPos);
    // "Transcribe again" on a voice message whose server offers a choice of
    // language: the owner asks which one, then starts the new task.
    void transcribeAgainRequested(int messageId, int fileId, const QPoint &globalPos);
    void selectionChanged(int count);
    void moreHistoryRequested();
    // Fired when the user has effectively "seen" the unread region — either
    // the dismiss timer expired with the divider above the viewport, or the
    // user interacted with the composer / sent a message. Listeners should
    // advance the server-side read marker so the divider doesn't reappear
    // on the next conversation switch.
    void unreadSeparatorDismissed();

protected:
    void paintEvent(QPaintEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    bool event(QEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private slots:
    void onRowsInserted(const QModelIndex &parent, int first, int last);
    void onRowsRemoved(const QModelIndex &parent, int first, int last);
    void onDataChanged(const QModelIndex &topLeft, const QModelIndex &bottomRight,
                       const QList<int> &roles);
    void onModelReset();

private:
    bool m_showReadStatus = true;

    void rebuildAllLayouts();
    void clampScroll();
    void clearHover();
    void updateHoverAt(const QPointF &pos);
    void refreshHoverFromCursor();
    int layoutIndexAtY(qreal viewportY) const;
    // layoutIndexAtY, except that a point on a photo of an album gives that
    // photo's row (the album's later rows take no height). Use it wherever the
    // row under the pointer is acted on.
    int rowAt(const QPointF &canvasPos) const;
    QString hitTestLink(const MessageLayout &ml, const QPointF &localPos) const;
    QString hitTestReaction(const MessageLayout &ml, const QPointF &localPos) const;
    int hitTestBodyCursor(const MessageLayout &ml, const QPointF &canvasPos) const;
    // The task box under a canvas point, when this message's boxes may be
    // ticked: its number and state. The glyph and the space after it count.
    bool taskBoxAt(const MessageLayout &ml, const QPointF &canvasPos,
                   int *box, bool *checked) const;
    bool m_taskRoomAllowsPosting = true;
    bool m_taskNoteToSelf = false;

    // ── Reaction pill geometry (single source for paintReactions AND
    // hitTestReaction — see ReactionLayout.h for why this must not fork) ──
    talq::ReactionLayoutParams reactionLayoutParams(const QRectF &barRect) const;
    struct ReactionFonts { QFont emoji, count; };
    ReactionFonts reactionFonts() const;

    // The pill under a canvas point, if any. hitTestReaction (clicks), the hover
    // prefetch and the "who reacted" tooltip all go through this ONE walk of the
    // pill geometry, so a tooltip can never describe a different pill than the
    // one a click would act on.
    struct ReactionPillHit {
        QString emoji;
        QString count;      // the number as the pill shows it
        QRectF  rect;       // canvas-absolute (subtract m_scrollY for the widget)
    };
    bool reactionPillAt(const MessageLayout &ml, const QPointF &canvasPos,
                        ReactionPillHit *out = nullptr) const;

    // ── Who reacted (logic: core/ReactionWhoLogic.h, fetch: ReactionWhoService) ──
    // What the pills of a row look like right now. A list of reactors is only
    // shown while this is unchanged from when it was fetched.
    QString reactionSignature(const MessageLayout &ml) const;
    talq::reactionwho::Labels reactionWhoLabels() const;
    // The pointer is resting on a pill: make sure the list is on its way. Called
    // from hover (so it is usually there by the time the tooltip opens), never
    // from paint.
    void observeReactionHover(const MessageLayout &ml, const QPointF &canvasPos);
    // Tooltip text for one pill from what is held now ("Loading…" while it is not).
    QString reactionTipHtml(const MessageLayout &ml, const ReactionPillHit &hit);
    void showReactionTip(const MessageLayout &ml, const ReactionPillHit &hit,
                         const QPoint &globalPos);
    ReactionWhoService *m_reactionWho = nullptr;
    // Which tooltip is up, so the answer arriving can replace its "Loading…". Only
    // the identity is kept: the pill under the pointer (its count, its rect) is
    // resolved again when the answer arrives. Cleared whenever any other tooltip is
    // raised.
    struct ReactionTip {
        QString token;
        int     messageId = 0;
        QString emoji;
        QPoint  globalPos;
    };
    ReactionTip m_reactionTip;
    bool isOnBodyText(const QPointF &canvasPos, int layoutIdx) const;
    void copySelectedText();
    QVariantMap variantMapFromLayout(const MessageLayout &ml) const;

    // ── Jump-to-bottom control (geometry and rules: painter/JumpToBottomLogic.h) ──
    // The layout is recomputed from live state every call rather than cached, so
    // paint, hit-test, hover and tooltip cannot disagree about where it is.
    talq::JumpToBottomLayout jumpToBottomLayout() const;
    // How many messages from other people are newer than m_seenNewestId.
    int  newMessagesBelow() const;
    // Record the newest real id currently in the view as "seen". Called whenever
    // the view is at the bottom.
    void syncSeenNewest();
    void paintJumpToBottom(QPainter *p);

    // ── Code-block copy chip (geometry and rules: painter/CodeCopyLogic.h) ──
    // One chip per fenced code block, drawn over the message body while the row
    // is hovered. The chips of a row are recomputed from the live body document
    // on every call, never stored: a MessageLayout is cached and y-translated by
    // translateLayoutY, which lists its rects by hand, so a stored absolute rect
    // would be silently wrong on every cache hit. Paint, hit-test, hover and
    // tooltip all go through codeChipsFor so they cannot disagree.
    struct CodeChip {
        int blockIndex = 0;            // ordinal of the code block within the message
        int blockPosition = 0;         // QTextBlock::position() in bodyDoc
        talq::CodeChipRect rect;       // canvas-absolute (add -m_scrollY to paint)
    };
    QVector<CodeChip> codeChipsFor(const MessageLayout &ml) const;
    // The chip under a canvas point, or nullptr-equivalent {blockIndex -1}.
    bool codeChipAt(const MessageLayout &ml, const QPointF &canvasPos,
                    CodeChip *out = nullptr) const;
    void paintCodeChips(QPainter *p, const MessageLayout &ml, qreal offsetY);
    // The plain text of one code block: entities decoded, line breaks as '\n',
    // indentation preserved. Empty when the block no longer exists.
    QString codeBlockText(const MessageLayout &ml, int blockIndex) const;
    void copyCodeBlock(int messageId, int blockIndex);

    // ── Code-block sideways scroll (geometry and rules: painter/CodeScrollLogic.h) ──
    // A top-level code block wider than its panel is laid out unwrapped
    // (talq::createBodyDoc) and scrolled sideways inside the panel, so columns
    // survive. Like the chips, a row's scrolling blocks are recomputed from the
    // live body document on every call and never stored in the cached
    // MessageLayout; the OFFSET is view state, kept in m_codeScrollX by
    // (message id, block ordinal) and clamped on every read. Paint, hit-test,
    // the wheel and the scrollbar drag all go through codeScrollsFor.
    struct CodeScroll {
        int blockIndex = 0;          // ordinal among the message's code blocks (the chip's numbering)
        int blockPosition = 0;       // QTextBlock::position() in bodyDoc
        QRectF panel;                // the VISIBLE panel, canvas-absolute
        qreal maxOffset = 0;         // how far it can scroll (always > 0 here)
        qreal offset = 0;            // the view's offset, clamped
        talq::CodeScrollBar bar;     // canvas-absolute (add -m_scrollY to paint)
    };
    QVector<CodeScroll> codeScrollsFor(const MessageLayout &ml) const;
    // The scrolling block whose panel, or the strip under it, is under a canvas point.
    bool codeScrollAt(const MessageLayout &ml, const QPointF &canvasPos,
                      CodeScroll *out = nullptr) const;
    // The scrolling block (message id, ordinal) in the current layouts, by id:
    // m_layouts may have been rebuilt since a press.
    bool findCodeScroll(int messageId, int blockIndex, CodeScroll *out) const;
    void setCodeScroll(int messageId, const CodeScroll &s, qreal offset);
    void beginCodeBarDrag(int messageId, int blockIndex, qreal x);
    // A canvas point in the body document's own coordinates, with the sideways
    // offset added over a scrolled block. False for a point beside a scrolled
    // panel (over lines it hides) unless clampToPanel holds it at the edge.
    bool bodyDocPoint(const MessageLayout &ml, const QPointF &canvasPos,
                      bool clampToPanel, QPointF *docPos) const;
    void paintCodeScrollBars(QPainter *p, const MessageLayout &ml,
                             const QVector<CodeScroll> &scrolls, qreal offsetY);

    // ── Painting helpers ──
    void paintDateSep(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintUnreadSep(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintSystemMessage(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintOwnMessage(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintOtherMessage(QPainter *p, const MessageLayout &ml, qreal offsetY);
    // The body text, its selection highlight and its emoji: ONE copy for both
    // message painters (they used to carry it twice, verbatim).
    void paintMessageBody(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintReplyQuote(QPainter *p, const MessageLayout &ml, qreal offsetY);
    // Poll card. Non-interactive by design - the dialog does the voting.
    void paintPollCard(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintSticker(QPainter *p, const MessageLayout &ml, qreal offsetY);
    static void drawTwoLines(QPainter *p, const QFont &font, const QString &text, const QRectF &r);
    PollCardService *m_polls = nullptr;
    void paintFileAttachment(QPainter *p, const MessageLayout &ml, qreal offsetY);
    // Albums (core/AlbumLogic.h): the bubble behind a block that has a caption or
    // pills, one photo's tile, and the marks of one photo (jump highlight, selection).
    void paintAlbumFrame(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintAlbumTile(QPainter *p, const MessageLayout &ml, const QRectF &fr);
    void paintAlbumTileMarks(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintSelectionCheck(QPainter *p, const QRectF &r, bool selected);
    // Audio attachment (voice messages and audio files): play/pause ring,
    // waveform, speed chip and a line with the length.
    void paintAudioAttachment(QPainter *p, const MessageLayout &ml, const QRectF &fr);
    static QString formatClock(qint64 ms);
    // The centred play mark of a video (album tile and single video poster).
    static void paintPlayMark(QPainter *p, const QRectF &over);

    // Geometry shared by the audio painter and the audio hit test, so a click
    // always lands on the control the pixels show. kAudioButtonZone is the
    // width reserved on the left for the round button (2 px inset + the button
    // + gap); kAudioRightPad is the room right of the speed chip.
    static constexpr qreal kAudioButtonZone = 48.0;
    static constexpr qreal kAudioRightPad   = 4.0;
    // One voice card's parts, from its fileRect (canvas or widget coordinates
    // alike: the same offset moves all of them). The ONLY place they are worked
    // out: paint, hit test, drag and tooltip all call it.
    struct VoiceCardRects {
        QRectF button;   // the play/pause ring
        QRectF wave;     // the waveform (a click or drag here seeks)
        QRectF speed;    // the speed chip
        QRectF meta;     // the line under the waveform: length, name, unheard dot
    };
    VoiceCardRects voiceCardRects(const QRectF &card) const;
    QFont voiceChipFont() const;
    // Where along the waveform `x` is, 0..1.
    static double waveFraction(const VoiceCardRects &r, qreal x);
    // A received voice message nobody has played here yet (PlayedVoiceStore).
    bool voiceUnplayed(const MessageLayout &ml) const;
    // A play, pause or seek on a card: asks for its waveform, remembers which
    // message it was (to mark it heard once it plays) and emits audioClicked.
    void voiceCardAction(int messageId, int fileId, const QString &fileName,
                         double fraction, bool onTrack);
    static constexpr qreal kTranscriptActionGap = 12.0;
    QRectF transcriptActionRect(const MessageLayout &ml, const QString &action) const;
    void paintTranscriptBar(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintTranscriptWell(QPainter *p, const QRectF &well) const;
    bool transcriptEligible(const MessageLayout &ml) const;
    // Timestamp floated over the bottom-right of an edge-to-edge image bubble,
    // on a dark scrim so it stays legible over any photo.
    void paintImageTimeOverlay(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void paintReactions(QPainter *p, const MessageLayout &ml, qreal offsetY);
    // Link-preview cards: ONE call per row from paintEvent (like the code chips),
    // not from the two near-duplicate message painters.
    void paintLinkCards(QPainter *p, const MessageLayout &ml, qreal offsetY);
    // A card arrived or changed shape: lay the rows out again, but keep the row
    // the reader is looking at where it is (see the .cpp for why the usual
    // "content grew, so scroll" rule is wrong for this).
    void rebuildKeepingAnchor();
    // What the view starts on, put back after a re-layout (rebuildKeepingAnchor,
    // and the "content grew" rule when the view is on a photo of an album). On a
    // photo it is measured from the photo's own tile or picture: a later photo of
    // an album has no height of its own, and its totalY is the END of the block.
    struct ViewAnchor {
        int messageId = 0;
        qreal offset = 0;          // from the row's top (totalY)
        bool inAlbum = false;
        bool onPicture = false;    // the row has a picture (fileRect)
        qreal pictureOffset = 0;   // from the picture's top
    };
    ViewAnchor viewAnchor() const;
    bool anchoredScrollY(const ViewAnchor &a, bool albumOnly, qreal *y) const;
    // The rows' and the albums' layout caches, always together.
    void clearLayoutCaches();
    // The "New messages" line is going away or moving: keep the album it split
    // apart split while this chat is open (see the .cpp for when).
    void rememberUnreadSplit();
    void paintHoverBar(QPainter *p, const MessageLayout &ml, qreal offsetY);
    void drawEmoji(QPainter *p, const QString &codepoints, const QRectF &rect);
    void paintMessageEmojis(QPainter *p, const MessageLayout &ml, qreal offsetY);

    // ── Hover bar geometry ──
    QRectF hoverBarReactRect(const MessageLayout &ml) const;
    QRectF hoverBarReplyRect(const MessageLayout &ml) const;

    // ── Image loading ──
    QImage fetchAvatar(const QString &userId);
    QImage fetchFilePreview(int fileId);
    void requestAvatar(const QString &userId);
    // isRetry=true is ONLY for requestFilePreview's own backoff-timer
    // continuation (see the QTimer::singleShot call in the .cpp). It bypasses
    // BOTH the m_previewPending "already in flight" guard and the initial
    // model/api null-check, so that the retry can re-enter without tripping
    // the guard meant for external callers. A new call site passing true
    // would silently reintroduce the duplicate-request race this parameter
    // exists to close — external callers (fetchFilePreview) must always use
    // the default isRetry=false.
    void requestFilePreview(int fileId, bool isRetry = false);
    // keepFileId: the preview just stored, never the one dropped (0 = none).
    void evictPreviewCache(int keepFileId = 0);

    // ── State ──
    MessageListModel *m_model = nullptr;
    AudioPlayer *m_audio = nullptr;
    void reportTrackedCard();
    int m_trackedMessage = 0;
    int m_trackedFile = 0;
    QRectF m_trackedRect;
    VoiceWaveform *m_waveforms = nullptr;
    PlayedVoiceStore m_played;
    // The message whose card asked to play `fileId`: marked heard when the
    // player reports that clip PLAYING (not on the click, which may only start
    // a download that fails).
    int m_playIntentMessage = 0;
    int m_playIntentFile = 0;
    // A left press on a voice card's waveform, held: the bars follow the
    // pointer and the release seeks. Claimed in mousePressEvent like the code
    // scrollbar, so a drag over the bars never selects text or messages.
    struct VoiceDrag {
        int messageId = 0;
        int fileId = 0;
        QString fileName;
        double fraction = 0.0;
        bool valid() const { return messageId != 0 && fileId > 0; }
    };
    VoiceDrag m_voiceDrag;
    SignalingClient *m_signaling = nullptr;
    QString m_myUserId;
    int m_unreadBoundary = 0;
    bool m_unreadSepDismissed = false;
    class QTimer *m_unreadSepDismissTimer = nullptr;   // single-shot 2s

    int m_highlightMessageId = 0;
    class QTimer *m_highlightTimer = nullptr;

    bool m_darkMode = true;
    PainterTheme::Theme m_themeId = PainterTheme::Theme::Vivid;
    qreal m_fontScale = 1.0;
    qreal m_scrollY = 0;
    bool  m_forcePinBottom = false;   // bug 1 — keep view at bottom across open-time reset storm
    // Jump-to-bottom control. The newest real message id that was in view the
    // last time the view was at the bottom (0 = not known yet); the badge counts
    // the messages from other people that are newer than it. Derived, never
    // incremented, so it needs no signal and clears itself on reaching the bottom.
    int   m_seenNewestId = 0;
    bool  m_jumpPressed = false;      // a press landed on the control and is not yet released
    bool  m_jumpHover = false;
    // Clicking the jump control or the scrollbar must not take keyboard focus
    // from the composer: this hands it back (see ClickFocusGuard.h).
    ClickFocusGuard m_focusGuard{this};
    qint64  m_jumpClickMs = 0;        // when the control last fired: see mouseDoubleClickEvent
    QPointF m_jumpClickPos;
    // Code-block copy chip state. A chip is identified by (message id, block
    // ordinal) -- an id, not a row index, because rebuildAllLayouts may replace
    // m_layouts between a press and its release.
    struct CodeChipKey {
        int messageId = 0;
        int blockIndex = -1;
        bool valid() const { return messageId != 0 && blockIndex >= 0; }
        bool operator==(const CodeChipKey &o) const {
            return messageId == o.messageId && blockIndex == o.blockIndex;
        }
    };
    CodeChipKey m_chipHover;          // the chip the pointer is on
    CodeChipKey m_chipPressed;        // a left press landed on this chip, not yet released
    CodeChipKey m_chipCopied;         // shows the tick until m_chipCopiedTimer fires
    class QTimer *m_chipCopiedTimer = nullptr;
    // Code-block sideways scroll: the offset of each block that has been moved,
    // (message id, block ordinal) -> px. View state; pruned with the messages.
    QHash<QPair<int, int>, qreal> m_codeScrollX;
    CodeChipKey m_codeBarHover;       // the scrollbar under the pointer (same key shape as a chip's)
    CodeChipKey m_codeBarDrag;        // a left press landed on this scrollbar, not yet released
    qreal m_codeBarGrab = 0;          // where along the thumb the drag holds it
    qreal m_contentHeight = 0;
    int m_hoveredIndex = -1;

    // Mouse drag state
    bool m_dragging = false;
    bool m_dragMoved = false;
    bool m_draggingScrollbar = false;
    qreal m_scrollbarThumbOffset = 0;   // Y offset from thumb top at press
    QString m_pressHit;  // hit test result saved at press time  // true if mouse moved >4px during drag
    QPointF m_pressCanvasPos;  // press position in canvas coordinates
    qreal m_dragStartY = 0;
    qreal m_dragStartScroll = 0;

    PainterTheme m_theme;

    // Cached background (bgPrimary + ambient glow + chat pattern) so the per-theme radial
    // gradient and the pattern are rasterised once per size/theme/pattern change, not
    // every paint. Held at device resolution so the pattern's fine lines stay crisp.
    QPixmap m_ambientCache;
    ChatPattern::Kind m_chatPattern = ChatPattern::defaultKind();

    // Layouts: index 0 = oldest message (top of view)
    // Model is newest-first, so m_layouts[i] corresponds to model row (rowCount - 1 - i)
    QVector<MessageLayout> m_layouts;

    // Per-message layout cache — messageId -> (cacheKey, layout). On rebuild,
    // a row whose key matches the cached entry is reused (with y-translation)
    // instead of re-running QTextDocument::setHtml + grapheme scan. Cleared
    // when width/theme/font changes invalidate every entry.
    QHash<int, QPair<QString, MessageLayout>> m_layoutCache;
    // The same for albums: first message id -> (the run's key, every row's layout,
    // without the "New messages" line). Cleared with m_layoutCache
    // (clearLayoutCaches) except when only the line moves, and trimmed to the
    // albums of the last layout pass.
    QHash<int, QPair<QString, QVector<MessageLayout>>> m_albumLayoutCache;
    // Messages the "New messages" line was above when it went away or moved: an
    // album stays split there while this chat is open (rememberUnreadSplit).
    // Cleared on a chat switch.
    QSet<int> m_albumSplitIds;
    // Messages that came in while TalQ was in front with this chat open, not read
    // yet: the line above one is there only until its read is answered, so its
    // split is let go (rememberUnreadSplit). Filled by rebuildAllLayouts, pruned
    // as reads move the line, cleared on a chat switch.
    QSet<int> m_watchedArrivals;
    // The room's newest message when this chat was opened, as the room list knew
    // it (0: not known). None up to it came in while the reader watched, though the
    // chat's first fetch brings them in after the cache.
    int m_openFloorId = 0;

    // Link previews. The service owns the cache and the requests; the timer
    // coalesces a burst of arriving cards (a history full of links) into one
    // layout pass.
    LinkPreviewService *m_linkPreviews = nullptr;
    VoiceTranscriptService *m_transcripts = nullptr;
    bool m_federatedRoom = false;
    class QTimer *m_cardRebuildTimer = nullptr;
    // Set only while rebuildKeepingAnchor() runs: switches off the "content
    // grew, so shift the scroll position" rule inside rebuildAllLayouts.
    bool m_keepAnchorRebuild = false;

    // Resize debounce — avoid full rebuild on every pixel of a window drag.
    class QTimer *m_resizeDebounceTimer = nullptr;
    qreal m_lastWidth = 0;

    // ── Chat-history load state ──
    // Tracks MessageListModel::isLoading() only to pick the empty-body text
    // (blank while loading vs "No messages yet" when done). The ANIMATED
    // loading line itself now lives in the header (HeaderPainter), wired from
    // the same loadingChanged signal in MainWindow — so there is no spinner in
    // the chat body any more.
    void updateLoadingState();
    bool m_modelLoading = false;

    // ── Image caches ──
    QHash<QString, QImage> m_avatarCache;   // userId -> circular avatar
    // userId -> when the download in flight for it began (believed only for
    // talq::avatarfetch::kPendingGiveUpMs; see core/AvatarFetchPolicy.h).
    QHash<QString, qint64> m_avatarPending;
    QHash<QString, qint64> m_avatarFetchedMs; // userId -> last fetch epoch-ms (TTL)
    QHash<int, QImage> m_previewCache;      // fileId -> preview image
    QHash<int, qreal> m_previewAspect;     // fileId -> height/width ratio (0 = unknown)
    // The same ratio for album tiles, NOT dropped with the preview's bytes: an
    // album laid out on a forgotten shape goes back to square tiles and changes
    // shape on screen. Cleared on a chat switch and trimmed to the files the
    // model still holds on every layout pass (rebuildAllLayouts), like the row
    // cache: a topic switch or the model's trim of old rows keeps the chat open.
    QHash<int, qreal> m_albumAspect;
    QSet<int> m_previewPending;            // in-flight preview requests
    int m_accountGen = 0;                  // forgetAccount(): answers asked for before it are dropped
    // An album's tiles, each preview scaled and CROPPED to its tile once
    // (paintAlbumTile), by file id: only what is painted. Redone when the preview
    // or the tile size changes; cleared on a chat switch. Past 64 the tile drawn
    // longest ago goes, one at a time: a tile on screen is drawn on every paint,
    // and its copy may be all that is left once its preview was evicted.
    struct TileImage {
        qint64 source = 0;   // QImage::cacheKey() of the preview it was made from
        QSize size;
        QImage image;
        quint64 used = 0;    // m_tileUse when last drawn
    };
    QHash<int, TileImage> m_tileImages;
    quint64 m_tileUse = 0;
    QHash<int, int> m_previewAttempts;     // fileId -> retry count (NC generates previews async)

    // ── Selection state ──
    bool m_selectionMode = false;
    QSet<int> m_selectedIds;

    // ── Text selection state (character-level, like common chat apps) ──
    TextSelection m_textSelection;
    bool m_textAnchorSet = false;  // true if mousePress landed on body text
    bool m_wordSelectMode = false; // true after double-click (extend by whole words)
    int m_wordAnchorStart = 0;     // original double-clicked word start
    int m_wordAnchorEnd = 0;       // original double-clicked word end
};
