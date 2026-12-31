#include "ChatPainter.h"
#include "core/StickerStore.h"
#include "core/AudioPlayer.h"
#include "core/PollCardService.h"
#include "painter/ChatClock.h"
#include "painter/VectorIcons.h"
#include "core/MarkdownHtml.h"
#include "core/OwnMessage.h"
#include "LayoutEngine.h"
#include "models/MessageListModel.h"
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>
#include <QWheelEvent>
#include <QMouseEvent>
#include <QHoverEvent>
#include <QCursor>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QKeyEvent>
#include <QMimeData>
#include <QFile>
#include <QTextStream>
#include <QTextDocument>
#include <QAbstractTextDocumentLayout>
#include <QRegularExpression>
#include <QNetworkReply>
#include <QTimer>
#include <QtMath>
#include <QApplication>
#include <QGuiApplication>
#include <QClipboard>
#include <QTextCursor>
#include <QMenu>
#include "core/ApiClient.h"
#include "core/AvatarFetchPolicy.h"
#include "core/LinkPreviewService.h"
#include "core/ReactionWhoService.h"
#include "core/TaskListLogic.h"
#include "core/EmojiData.h"
#include "core/SignalingClient.h"
#include "painter/ReactionLayout.h"
#include "VectorIcons.h"
#include "BodyDoc.h"
#include <QTextDocumentFragment>
#include <QTextBlock>
#include <QTextLayout>
#include <QTextLine>
#include <QFontMetricsF>
#include <QDateTime>
#include <QHelpEvent>
#include <QToolTip>
#include <QElapsedTimer>
#include "core/TalqLog.h"

void ChatPainter::setSignaling(SignalingClient *signaling)
{
    if (signaling == m_signaling) return;
    m_signaling = signaling;
    if (m_signaling) {
        connect(m_signaling, &SignalingClient::peerClientInfoChanged,
                this, [this]() { update(); });
    }
}

qint64 ChatPainter::avatarCacheBytes() const
{
    qint64 total = 0;
    for (auto it = m_avatarCache.cbegin(); it != m_avatarCache.cend(); ++it)
        total += it.value().sizeInBytes();
    return total;
}

qint64 ChatPainter::previewCacheBytes() const
{
    qint64 total = 0;
    for (auto it = m_previewCache.cbegin(); it != m_previewCache.cend(); ++it)
        total += it.value().sizeInBytes();
    return total;
}

qint64 ChatPainter::layoutCacheBytes() const
{
    // QTextDocument size is hard to query exactly. Estimate as
    // characters × 2 (UTF-16) + layout overhead (~200 bytes per doc).
    qint64 total = 0;
    for (auto it = m_layoutCache.cbegin(); it != m_layoutCache.cend(); ++it) {
        const auto &ml = it.value().second;
        if (ml.bodyDoc)
            total += ml.bodyDoc->characterCount() * 2 + 200;
        total += sizeof(MessageLayout);
    }
    return total;
}

ChatPainter::ChatPainter(QWidget *parent)
    : QWidget(parent)
    , m_theme(m_darkMode, m_fontScale)
{
    setAttribute(Qt::WA_Hover);
    setMouseTracking(true);
    setAcceptDrops(true);
    setFocusPolicy(Qt::ClickFocus);

    m_unreadSepDismissTimer = new QTimer(this);
    m_unreadSepDismissTimer->setSingleShot(true);
    m_unreadSepDismissTimer->setInterval(2000);
    connect(m_unreadSepDismissTimer, &QTimer::timeout, this, [this]() {
        rememberUnreadSplit();   // the reader scrolled past it
        m_unreadSepDismissed = true;
        rebuildAllLayouts();
        emit unreadSeparatorDismissed();
    });

    m_highlightTimer = new QTimer(this);
    m_highlightTimer->setSingleShot(true);
    m_highlightTimer->setInterval(2000);
    connect(m_highlightTimer, &QTimer::timeout, this, [this]() {
        m_highlightMessageId = 0;
        update();
    });

    // The tick a code block's copy chip shows after it has copied.
    m_chipCopiedTimer = new QTimer(this);
    m_chipCopiedTimer->setSingleShot(true);
    m_chipCopiedTimer->setInterval(talq::kCodeChipCopiedMs);
    connect(m_chipCopiedTimer, &QTimer::timeout, this, [this]() {
        m_chipCopied = {};
        update();
    });

    // Link previews. A card arriving changes the height of its row; a history
    // full of links answers in a burst, so the re-layout is coalesced rather than
    // run once per answer. A picture arriving changes nothing but pixels.
    m_linkPreviews = new LinkPreviewService(this);
    m_polls = new PollCardService(this);
    connect(m_polls, &PollCardService::changed, this, qOverload<>(&QWidget::update));
    m_transcripts = new VoiceTranscriptService(this);
    // A voice card's bars arriving change no height: a repaint shows them.
    m_waveforms = new VoiceWaveform(this);
    connect(m_waveforms, &VoiceWaveform::shapeReady, this, [this](int) { update(); });
    m_cardRebuildTimer = new QTimer(this);
    m_cardRebuildTimer->setSingleShot(true);
    m_cardRebuildTimer->setInterval(60);
    connect(m_cardRebuildTimer, &QTimer::timeout, this, [this]() { rebuildKeepingAnchor(); });
    connect(m_linkPreviews, &LinkPreviewService::cardReady, this,
            [this](const QString &) { m_cardRebuildTimer->start(); });
    connect(m_linkPreviews, &LinkPreviewService::thumbReady, this,
            [this](const QString &) { update(); });
    // A transcript's state or text, or the server's offer, changing re-lays the chat
    // out through the same coalesced pass, which keeps the view where it is.
    connect(m_transcripts, &VoiceTranscriptService::changed, this,
            [this](const QString &) { m_cardRebuildTimer->start(); });
    connect(m_transcripts, &VoiceTranscriptService::availabilityChanged, this,
            [this](bool) { m_cardRebuildTimer->start(); });

    // Who reacted. The list is fetched when the pointer rests on a pill; if the
    // tooltip opened before the answer came, "Loading…" is replaced in place.
    // Only while that same tooltip is still up, so a late answer can never overwrite
    // some other tooltip (the timestamp's, say). The pill under the pointer is
    // resolved AGAIN here, not remembered from when the tooltip opened: rows are laid
    // out again while a tooltip is up (another person's reaction arrives on the
    // long-poll), and a pill can change its count or slide away from under a pointer
    // that has not moved. If the pointer is no longer on the pill the tooltip was
    // opened for, it is closed.
    m_reactionWho = new ReactionWhoService(this);
    connect(m_reactionWho, &ReactionWhoService::reactorsReady, this,
            [this](const QString &token, int messageId) {
        const ReactionTip tip = m_reactionTip;
        if (tip.messageId != messageId || tip.token != token || !QToolTip::isVisible())
            return;
        for (const MessageLayout &ml : std::as_const(m_layouts)) {
            if (ml.messageId != messageId)
                continue;
            const QPointF canvas = QPointF(mapFromGlobal(QCursor::pos())) + QPointF(0, m_scrollY);
            ReactionPillHit hit;
            if (!reactionPillAt(ml, canvas, &hit) || hit.emoji != tip.emoji) {
                QToolTip::hideText();
                m_reactionTip = {};
                return;
            }
            showReactionTip(ml, hit, tip.globalPos);
            return;
        }
    });

    // Coalesce resize-driven rebuilds — window drags fire resizeEvent every
    // pixel. 50ms idle is below human "delay" threshold but well above the
    // ~16ms drag-event cadence.
    m_resizeDebounceTimer = new QTimer(this);
    m_resizeDebounceTimer->setSingleShot(true);
    m_resizeDebounceTimer->setInterval(50);
    connect(m_resizeDebounceTimer, &QTimer::timeout,
            this, &ChatPainter::rebuildAllLayouts);
}

void ChatPainter::updateLoadingState()
{
    // Only tracks loading so the empty body shows blank (while loading) vs
    // "No messages yet" (when done). The animated loading line is the header's
    // job now (HeaderPainter), so there is no spinner/timers here.
    const bool loading = m_model && m_model->isLoading();
    if (loading == m_modelLoading) return;
    m_modelLoading = loading;
    update();
}

// ═══════════════════════════════════════════════════════
// Properties
// ═══════════════════════════════════════════════════════

void ChatPainter::setAudioPlayer(AudioPlayer *player)
{
    if (player == m_audio)
        return;
    if (m_audio)
        disconnect(m_audio, nullptr, this, nullptr);
    m_audio = player;
    if (m_audio) {
        // Every tick is a repaint of the progress head. update() over the whole
        // viewport rather than the one bubble's rect: the active clip's row can
        // be scrolled, re-laid-out or gone between ticks, so there is no rect
        // that is reliably still its own.
        connect(m_audio, &AudioPlayer::changed, this,
                qOverload<>(&QWidget::update));
        // "Heard" once the clip a card asked for actually plays.
        connect(m_audio, &AudioPlayer::changed, this, [this]() {
            if (m_playIntentMessage != 0 && m_audio->isPlaying()
                && m_audio->currentFileId() == m_playIntentFile) {
                m_played.mark(m_playIntentMessage);
                m_playIntentMessage = 0;
                m_playIntentFile = 0;
            }
        });
    }
    update();
}

void ChatPainter::forgetAccount()
{
    ++m_accountGen;
    m_avatarCache.clear();
    m_avatarPending.clear();
    m_previewCache.clear();
    m_previewPending.clear();
    m_previewAttempts.clear();
    m_previewAspect.clear();
    m_albumAspect.clear();
    m_tileImages.clear();
    clearLayoutCaches();
    invalidateAvatars();
}

void ChatPainter::setVoiceAccount(const QString &scope)
{
    m_played.setAccount(scope);
    update();
}

void ChatPainter::setModel(MessageListModel *mdl)
{
    if (mdl == m_model)
        return;

    if (m_selectionMode)
        exitSelectionMode();

    // Disconnect old model
    if (m_model) {
        disconnect(m_model, nullptr, this, nullptr);
    }

    m_model = mdl;
    // A set that came just now turns the emoji of its stickers into their pictures.
    disconnect(&talq::stickers::Store::instance(), nullptr, this, nullptr);
    connect(&talq::stickers::Store::instance(), &talq::stickers::Store::changed, this, [this]() {
        clearLayoutCaches();
        rebuildKeepingAnchor();
        update();
    });
    m_linkPreviews->setApi(m_model ? m_model->api() : nullptr);
    m_transcripts->setApi(m_model ? m_model->api() : nullptr);
    m_polls->setApi(m_model ? m_model->api() : nullptr);
    m_reactionWho->setApi(m_model ? m_model->api() : nullptr);

    // Clear file preview caches on model switch (avatars persist across conversations)
    m_previewCache.clear();
    m_previewPending.clear();
    m_previewAspect.clear();
    m_albumAspect.clear();
    // This clear() is a no-op in practice: setModel() has exactly one call
    // site (MainWindow's one-time constructor), so it runs once on empty
    // maps and never again. The real bound on m_previewAttempts is in
    // requestFilePreview()'s finished handler below — every terminal state
    // (success, give-up, decode-failure) removes the fileId's entry there,
    // so nothing grows unbounded regardless of room switches.
    m_previewAttempts.clear();
    clearLayoutCaches();

    // Connect new model
    if (m_model) {
        connect(m_model, &QAbstractItemModel::rowsInserted, this, &ChatPainter::onRowsInserted);
        connect(m_model, &QAbstractItemModel::rowsRemoved, this, &ChatPainter::onRowsRemoved);
        connect(m_model, &QAbstractItemModel::dataChanged, this, &ChatPainter::onDataChanged);
        connect(m_model, &QAbstractItemModel::modelReset, this, &ChatPainter::onModelReset);
        connect(m_model, &MessageListModel::pollTouched, m_polls, &PollCardService::touch);
        connect(m_model, &MessageListModel::unreadBoundaryChanged, this, [this]() {
            setUnreadBoundary(m_model->unreadBoundary());
        });
        connect(m_model, &MessageListModel::loadingChanged,
                this, &ChatPainter::updateLoadingState);
        // A chat switch (or a reopen, which is a switch away and back): what was
        // kept for the chat that was open goes with it. Emitted after its rows are
        // gone and before the next chat's arrive.
        connect(m_model, &MessageListModel::conversationTokenChanged, this, [this]() {
            m_albumSplitIds.clear();
            m_tileImages.clear();
            m_albumAspect.clear();    // bounded to one chat; the preview cache's copy stays
            m_watchedArrivals.clear();
            m_openFloorId = m_model ? m_model->roomLastMessageId() : 0;
        });
        setUnreadBoundary(m_model->unreadBoundary());  // initial pull
    } else {
        m_modelLoading = false;
    }

    updateLoadingState();   // reflect the new model's current fetch state
    rebuildAllLayouts();
}

void ChatPainter::setMyUserId(const QString &id)
{
    if (m_myUserId == id) return;
    // A different account (not the first sign-in of this run, which must keep
    // the waveforms already on disk): the cards' shapes were fetched as the
    // previous user.
    if (!m_myUserId.isEmpty())
        m_waveforms->clear();
    m_myUserId = id;
    // A different account: a preview fetched with the previous user's credentials
    // is not shown to this one.
    m_linkPreviews->clear();
    m_transcripts->setAccount(id);
    m_polls->clear();               // the user's own votes are in them
    m_reactionWho->clear();         // names fetched as the previous user are not for this one
    m_reactionTip = {};
    clearLayoutCaches();          // isOwn flips → all rows invalid
    rebuildAllLayouts();
}

void ChatPainter::setFederatedRoom(bool federated)
{
    if (m_federatedRoom == federated) return;
    m_federatedRoom = federated;
    m_cardRebuildTimer->start();
}

// Whether a row has the Transcribe control: the server offers speech-to-text, the
// room is not federated, and it is a voice message the server has (a real file and
// message id, not sending or failed). The layout pass checks the same on the model.
bool ChatPainter::transcriptEligible(const MessageLayout &ml) const
{
    return m_transcripts->available() && !m_federatedRoom && ml.isVoiceMessage
        && ml.fileId > 0 && ml.messageId > 0 && !ml.isSystem
        && ml.sendStatus != QLatin1String("sending")
        && ml.sendStatus != QLatin1String("failed");
}

void ChatPainter::setLinkPreviewsEnabled(bool on)
{
    if (m_linkPreviews->enabled() == on)
        return;
    m_linkPreviews->setEnabled(on);   // off also forgets what was fetched
    clearLayoutCaches();            // cards take room, so every row with one is stale
    rebuildAllLayouts();
}

bool ChatPainter::linkPreviewsEnabled() const
{
    return m_linkPreviews->enabled();
}

// A link-preview card arrived (or went away). The usual rule in
// rebuildAllLayouts -- "content grew and we are not at the bottom, so shift the
// scroll position by the growth" -- is right for older history prepended at the
// TOP and wrong here: a card can appear in a row below the viewport, and the
// shift would scroll the reader away from what they are reading. So pin the row
// at the top of the view instead: remember it and how far into it the view
// starts, lay out, and put the view back on the same spot of the same row.
// At the bottom nothing is pinned -- the usual stay-at-the-bottom rule keeps the
// newest message in view as the row above it grows.
void ChatPainter::rebuildKeepingAnchor()
{
    if (m_layouts.isEmpty() || atBottom() || m_forcePinBottom) {
        rebuildAllLayouts();
        return;
    }
    const ViewAnchor anchor = viewAnchor();

    m_keepAnchorRebuild = true;
    rebuildAllLayouts();
    m_keepAnchorRebuild = false;

    qreal y = 0;
    if (anchoredScrollY(anchor, /*albumOnly=*/false, &y))
        setScrollY(y);
}

// The point a re-layout puts back where it was: the message at the top of the
// view and how far into it the view starts. On an album that is the PHOTO there,
// measured from its own tile. The row under the top of the view is always the
// album's first (the others take no height), and after a re-layout that message
// can be a later row of a bigger album, whose totalY is the END of the block:
// pinning on it put the view at the end of the album.
ChatPainter::ViewAnchor ChatPainter::viewAnchor() const
{
    ViewAnchor a;
    int idx = layoutIndexAtY(m_scrollY);
    if (idx < 0 || idx >= m_layouts.size())
        return a;
    if (m_layouts[idx].albumIndex == 0) {
        // The tile that starts nearest above the top of the view; the first one
        // when the view starts above them all (on the name, or a line).
        const int head = idx;
        const int n = m_layouts[head].albumCount;
        for (int k = 1; k < n && head + k < m_layouts.size(); ++k) {
            const MessageLayout &m = m_layouts[head + k];
            if (m.albumIndex != k)
                break;
            if (!m.fileRect.isNull() && m.fileRect.top() <= m_scrollY
                && m.fileRect.top() > m_layouts[idx].fileRect.top())
                idx = head + k;
        }
    }
    const MessageLayout &ml = m_layouts[idx];
    if (ml.messageId <= 0)
        return a;
    a.messageId = ml.messageId;
    a.offset = m_scrollY - ml.totalY;
    a.inAlbum = ml.albumIndex >= 0;
    if (!ml.fileRect.isNull()) {
        a.onPicture = true;
        a.pictureOffset = m_scrollY - ml.fileRect.top();
    }
    return a;
}

// Where the view goes to show `a` again after a re-layout. False when its
// message is gone, or (albumOnly) when it neither was nor is a photo of an album:
// the caller's own rule then stays in charge, as it always was.
bool ChatPainter::anchoredScrollY(const ViewAnchor &a, bool albumOnly, qreal *y) const
{
    if (a.messageId <= 0)
        return false;
    for (const MessageLayout &ml : m_layouts) {
        if (ml.messageId != a.messageId)
            continue;
        const bool album = a.inAlbum || ml.albumIndex >= 0;
        if (albumOnly && !album)
            return false;
        if (album && a.onPicture && !ml.fileRect.isNull()) {
            // On the photo, wherever its album put it now (or where it is drawn on
            // its own, if it left the album). Never past the end of the block (or
            // row) it is in now: an unchanged album lands exactly where it was,
            // the view on its pills or caption included.
            const qreal end = ml.albumIndex >= 0 ? ml.albumRect.bottom()
                                                 : ml.totalY + ml.totalHeight;
            *y = qMin(ml.fileRect.top() + a.pictureOffset, end - 1);
        } else {
            // Never past the row's own end: if the row shrank, land on its last pixel.
            *y = ml.totalY + qMin(a.offset, qMax<qreal>(0, ml.totalHeight - 1));
        }
        return true;
    }
    return false;
}

// Every cached layout, the rows' and the albums'. One call, so an album cannot
// outlive a change (theme, width, font, account, a model reset) that dropped the
// rows it is made of. The "New messages" line moving clears only the rows' cache
// (setUnreadBoundary, dismissUnreadSeparator): an album is cached without the
// line, which is added to each pass's copy, so it stays valid, and the read
// answer that moves the line comes after every message that arrives.
void ChatPainter::clearLayoutCaches()
{
    m_layoutCache.clear();
    m_albumLayoutCache.clear();
}

// The "New messages" line is about to go away or move. Where it split a run of
// photos, the run stays split for as long as this chat stays open
// (m_albumSplitIds, forgotten on a chat switch), so the line going never merges
// two albums in front of the reader, nor above the view, where the height the
// merge takes away would make the view jump. Two lines are let go:
//  - one wholly below the view: the reader never saw that split, and merging
//    there moves nothing on screen;
//  - one above a message that came in while TalQ was in front
//    (m_watchedArrivals): its read is already on its way, so the line is there
//    only for a moment, and keeping THAT split would stop photos sent one by one
//    from ever forming an album. Unless it is above the view while the view is
//    not held at the bottom: then the merge would move the view.
// Whether the reader is at the bottom does not decide it otherwise: photos that
// came while TalQ was in the background stay split when the reader comes back.
void ChatPainter::rememberUnreadSplit()
{
    for (const MessageLayout &ml : std::as_const(m_layouts)) {
        if (!ml.showUnreadSep)
            continue;
        if (ml.messageId <= 0)
            return;
        const QRectF &line = ml.unreadSepRect;
        if (line.top() >= m_scrollY + height())
            return;                                            // below the view
        const bool aboveView = line.bottom() < m_scrollY;     // as the 2 s timer judges it
        const bool heldAtBottom = atBottom() || m_forcePinBottom;
        if (m_watchedArrivals.contains(ml.messageId) && !(aboveView && !heldAtBottom))
            return;
        m_albumSplitIds.insert(ml.messageId);
        return;
    }
}

void ChatPainter::setUnreadBoundary(int id)
{
    if (m_unreadBoundary == id) return;
    rememberUnreadSplit();   // the line moves or goes
    // Read up to `id` now. The line stands above one of those again only after
    // "Mark as unread" (the boundary going back), and that line is a real one.
    if (id < m_unreadBoundary) {
        m_watchedArrivals.clear();
    } else {
        const QSet<int> watched = m_watchedArrivals;
        for (int w : watched)
            if (w <= id)
                m_watchedArrivals.remove(w);
    }
    m_unreadBoundary = id;
    m_unreadSepDismissed = false;
    if (m_unreadSepDismissTimer) m_unreadSepDismissTimer->stop();
    m_layoutCache.clear();          // unread-sep row identity changes (albums: see clearLayoutCaches)
    rebuildAllLayouts();
}

void ChatPainter::dismissUnreadSeparator()
{
    if (m_unreadSepDismissed) return;
    rememberUnreadSplit();
    m_unreadSepDismissed = true;
    if (m_unreadSepDismissTimer) m_unreadSepDismissTimer->stop();
    m_layoutCache.clear();          // albums are cached without the line (clearLayoutCaches)
    rebuildAllLayouts();
    emit unreadSeparatorDismissed();
}

void ChatPainter::scrollToMessage(int messageId)
{
    for (const auto &ml : m_layouts) {
        if (ml.messageId != messageId) continue;
        // A photo of an album has no height of its own: its tile is where it is
        // (the highlight goes on that tile, paintAlbumTileMarks).
        const qreal centre = (ml.albumIndex >= 0 && !ml.fileRect.isNull())
            ? ml.fileRect.center().y() : ml.totalY + ml.totalHeight / 2.0;
        qreal target = centre - height() / 2.0;
        setScrollY(qBound(0.0, target, qMax(0.0, m_contentHeight - qreal(height()))));
        m_highlightMessageId = messageId;
        m_highlightTimer->start();
        update();
        return;
    }
}

void ChatPainter::setDarkMode(bool dark)
{
    if (m_darkMode == dark) return;
    m_darkMode = dark;
    m_theme = PainterTheme(m_darkMode, m_fontScale);
    m_ambientCache = QPixmap();      // theme changed → re-rasterise background
    // bodyDoc is theme-bound twice over: its font, and (since the formatted-run
    // colours moved out of the message HTML into PainterTheme::richTextStyleSheet)
    // the ink on <pre>/<code>/<a>/mentions, which Qt resolves at setHtml time.
    // Clearing the cache is what re-inks them; without it a theme switch would
    // keep the previous theme's code fill and link colour.
    clearLayoutCaches();
    rebuildAllLayouts();
}

void ChatPainter::setTheme(PainterTheme::Theme t)
{
    if (m_themeId == t) return;
    m_themeId = t;
    m_theme = PainterTheme(t, m_fontScale);
    m_ambientCache = QPixmap();      // theme changed → re-rasterise background
    clearLayoutCaches();
    rebuildAllLayouts();
}

void ChatPainter::setChatPattern(ChatPattern::Kind k)
{
    if (m_chatPattern == k) return;
    m_chatPattern = k;
    m_ambientCache = QPixmap();      // pattern changed → re-rasterise background
    update();
}

void ChatPainter::setFontScale(qreal scale)
{
    if (qFuzzyCompare(m_fontScale, scale)) return;
    m_fontScale = scale;
    // From the active THEME, not from the dark/light bool: the bool shim maps
    // to Vivid or Paper only, so a font-size change silently dropped Ember,
    // Warm (and Paper's own tokens) for Vivid's while m_themeId still said
    // otherwise -- and setTheme(sameTheme) returns early, so nothing repaired it.
    // Every colour in the chat view, the code panel and its copy chip included,
    // follows m_theme. Found by driving the real ChatPainter offscreen.
    m_theme = PainterTheme(m_themeId, m_fontScale);
    m_ambientCache = QPixmap();
    clearLayoutCaches();
    rebuildAllLayouts();
}

bool ChatPainter::atBottom() const
{
    return m_contentHeight <= height() || m_scrollY >= m_contentHeight - height() - 5;
}

void ChatPainter::setScrollY(qreal y)
{
    bool wasAtBottom = atBottom();
    m_scrollY = y;
    clampScroll();
    // bug 1 — release the open-time bottom-pin as soon as a scroll lands
    // OFF the bottom. Only a genuine user scroll-up does this; the programmatic
    // scrollToBottom() always lands AT the bottom and keeps the pin. So the
    // pin never traps the user away from history, yet survives the whole
    // open-time cache-load/refreshLatest reset storm.
    if (m_forcePinBottom && !atBottom())
        m_forcePinBottom = false;
    // Reaching the bottom by ANY route (wheel, scrollbar, the jump control,
    // a send) is what "seen" means: it clears the jump control's count.
    if (atBottom())
        syncSeenNewest();
    if (wasAtBottom != atBottom())
        emit atBottomChanged();
    emit scrollYChanged();
    reportTrackedCard();
    // Hover and the cursor follow the CONTENT, not just the mouse: a scrollbar
    // drag, a jump to a quoted message and a scrollToBottom all move the rows
    // under a stationary pointer, and the hover bar and code chips stayed on
    // the row that had been there until the mouse next moved.
    refreshHoverFromCursor();

    // Prefetch older history BEFORE the user reaches the very top: fire when
    // within ~1.5 viewports of the top so the next page (200 msgs) loads while
    // there is still buffer to scroll, making the load spinner invisible.
    // Debounced implicitly because MessageListModel ignores re-entrant loads
    // while m_loading; a prefetch and a later user scroll converge on the same
    // single-flight loadHistory. Keep the m_contentHeight>height() guard so it
    // never fires on a short, non-scrollable chat.
    const qreal prefetchLead = qMax(200.0, height() * 1.5);
    if (m_scrollY < prefetchLead && m_contentHeight > height())
        emit moreHistoryRequested();

    // Unread divider auto-clear: if the separator has scrolled above the
    // viewport top, start a 2-second dismissal timer. If the user scrolls
    // back before it fires, cancel.
    if (!m_unreadSepDismissed && m_unreadSepDismissTimer) {
        qreal sepBottom = -1;
        for (const auto &ml : m_layouts) {
            if (ml.showUnreadSep) {
                sepBottom = ml.unreadSepRect.bottom();
                break;
            }
        }
        if (sepBottom > 0) {
            bool aboveViewport = sepBottom < m_scrollY;
            if (aboveViewport && !m_unreadSepDismissTimer->isActive())
                m_unreadSepDismissTimer->start();
            else if (!aboveViewport && m_unreadSepDismissTimer->isActive())
                m_unreadSepDismissTimer->stop();
        }
    }

    update();
}

void ChatPainter::scrollToBottom()
{
    setScrollY(qMax(0.0, m_contentHeight - height()));
}

void ChatPainter::pinToBottom()
{
    // bug 1 — set the "keep me at the bottom" intent for a freshly-opened
    // conversation and scroll there now. Every subsequent rebuildAllLayouts
    // (cache insert, refreshLatest reset, the ~1s-later poll delivery) will
    // re-land at the true bottom while the flag holds, so newly-arrived
    // messages are never left below the fold by the open-time reset churn.
    // setScrollY clears the flag the moment the user scrolls up.
    m_forcePinBottom = true;
    // A new conversation's ids are unrelated to the last one's, so drop the
    // jump control's "seen" marker rather than count against a stale one. The
    // scroll below, and every rebuild while the pin holds, re-syncs it.
    m_seenNewestId = 0;
    scrollToBottom();
}

// ─── Jump-to-bottom control ─────────────────────────
// Geometry, the show/hide rule and the count live in JumpToBottomLogic.h so the
// painter and the hit-test cannot disagree; these are the thin adapters.

talq::JumpToBottomLayout ChatPainter::jumpToBottomLayout() const
{
    return talq::layoutJumpToBottom(
        width(), height(),
        talq::jumpToBottomVisible(atBottom(), m_selectionMode),
        newMessagesBelow(), PainterTheme::badgeHeight);
}

int ChatPainter::newMessagesBelow() const
{
    // While the open-time pin holds the view is still re-landing at the bottom
    // and m_seenNewestId may belong to the previous conversation: nothing is
    // "below" yet.
    if (m_forcePinBottom)
        return 0;
    return talq::countNewBelow(int(m_layouts.size()), [this](int i) {
        const MessageLayout &ml = m_layouts[i];
        return talq::JumpRowFacts{ml.messageId, ml.isOwn, ml.isSystem};
    }, m_seenNewestId);
}

void ChatPainter::syncSeenNewest()
{
    m_seenNewestId = talq::newestRealId(int(m_layouts.size()), [this](int i) {
        const MessageLayout &ml = m_layouts[i];
        return talq::JumpRowFacts{ml.messageId, ml.isOwn, ml.isSystem};
    });
}

void ChatPainter::paintJumpToBottom(QPainter *p)
{
    const talq::JumpToBottomLayout jl = jumpToBottomLayout();
    if (!jl.visible)
        return;

    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);

    // A calm bgSurface disc with a text-tier RING, no shadow (Flat-But-Stateful).
    // The ring is what makes it findable: the control floats over the chat
    // ground, peer bubbles and -- at the right edge -- your own bubble, and a
    // fill alone vanishes on the one that shares it (a peer bubble IS bgSurface).
    // A hairline divider was the first attempt and was invisible; the colours
    // live in PainterTheme::floatingButton() so the conformance suite scores
    // exactly what is painted here.
    const PainterTheme::FloatingButtonColors col = m_theme.floatingButton();
    constexpr qreal kRingW = 1.5;
    const QRectF btn(jl.button.x, jl.button.y, jl.button.w, jl.button.h);
    p->setPen(QPen(m_jumpHover ? col.ringHover : col.ring, kRingW));
    p->setBrush(m_jumpHover ? col.fillHover : col.fill);
    // Inset by half the pen so the stroke stays inside the rect the hit test uses.
    p->drawEllipse(btn.adjusted(kRingW / 2, kRingW / 2, -kRingW / 2, -kRingW / 2));

    // Down chevron.
    const QPointF c = btn.center();
    p->setPen(QPen(m_jumpHover ? col.glyphHover : col.glyph,
                   2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p->setBrush(Qt::NoBrush);
    QPainterPath chevron;
    chevron.moveTo(c.x() - 6.5, c.y() - 3.0);
    chevron.lineTo(c.x(),       c.y() + 3.0);
    chevron.lineTo(c.x() + 6.5, c.y() - 3.0);
    p->drawPath(chevron);

    // Count: the in-app plain-unread badge (DESIGN.md), same fill and ink as
    // the sidebar's.
    if (!jl.badge.isNull()) {
        const QRectF b(jl.badge.x, jl.badge.y, jl.badge.w, jl.badge.h);
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.unreadBadge);
        p->drawRoundedRect(b, b.height() / 2.0, b.height() / 2.0);

        QFont f;
        f.setPixelSize(PainterTheme::badgeFontSize);
        f.setWeight(QFont::DemiBold);
        p->setFont(f);
        p->setPen(m_theme.inkOn(m_theme.unreadBadge));
        p->drawText(b, Qt::AlignCenter, QString::fromStdString(jl.badgeText));
    }
    p->restore();
}

// ═══════════════════════════════════════════════════════
// Code-block copy chip
// ═══════════════════════════════════════════════════════

// "<prefix><messageId>:<blockIndex>" -> key, or false. Integers only on
// purpose: see the avatar: token's comment in hitTestAt.
static bool parseBlockToken(const QString &hit, QLatin1String prefix,
                            int *messageId, int *blockIndex)
{
    if (!hit.startsWith(prefix)) return false;
    const QStringList parts = hit.mid(prefix.size()).split(QLatin1Char(':'));
    if (parts.size() != 2) return false;
    bool okId = false, okIdx = false;
    const int id = parts[0].toInt(&okId);
    const int idx = parts[1].toInt(&okIdx);
    if (!okId || !okIdx) return false;
    *messageId = id;
    *blockIndex = idx;
    return true;
}

// "codecopy:<messageId>:<blockIndex>": a code block's copy chip.
static bool parseCodeCopyToken(const QString &hit, int *messageId, int *blockIndex)
{
    return parseBlockToken(hit, QLatin1String("codecopy:"), messageId, blockIndex);
}

// "codescroll:<messageId>:<blockIndex>": a wide code block's sideways scrollbar.
static bool parseCodeScrollToken(const QString &hit, int *messageId, int *blockIndex)
{
    return parseBlockToken(hit, QLatin1String("codescroll:"), messageId, blockIndex);
}

QVector<ChatPainter::CodeChip> ChatPainter::codeChipsFor(const MessageLayout &ml) const
{
    QVector<CodeChip> chips;
    if (!ml.bodyDoc || ml.bodyRect.isNull())
        return chips;
    if (!talq::codeChipsOffered(m_selectionMode, ml.isSystem,
                                ml.sendStatus == QLatin1String("sending"),
                                ml.sendStatus == QLatin1String("failed"),
                                ml.messageId))
        return chips;

    int ordinal = 0;
    for (QTextBlock b = ml.bodyDoc->begin(); b.isValid(); b = b.next()) {
        if (!talq::isCodeBlock(b)) continue;

        // The painted panel (talq::codeBlockPanel): blockBoundingRect, which
        // excludes the block's own margins and equals the fill (pixel-scanned),
        // with x from the layout position. For a block that scrolls sideways it
        // is the VISIBLE panel -- its bounding rect is as wide as its widest
        // line -- so the chip stays in the gutter beside what is shown.
        const QRectF panel = talq::codeBlockPanel(b).panel;

        CodeChip c;
        c.blockIndex = ordinal++;
        c.blockPosition = b.position();
        // The rect is canvas-absolute, and so is the visible band: the canvas
        // y of the viewport's top is the scroll offset (hitTestAt adds it the
        // same way). A block taller than the viewport keeps its chip on screen.
        talq::CodeChipView view;
        view.known = true;
        view.top = m_scrollY;
        c.rect = talq::layoutCodeChip(ml.bodyRect.x() + panel.x(), ml.bodyRect.y() + panel.y(),
                                      panel.width(), panel.height(), {}, view);
        if (c.rect.visible)
            chips.append(c);
    }
    return chips;
}

bool ChatPainter::codeChipAt(const MessageLayout &ml, const QPointF &canvasPos,
                             CodeChip *out) const
{
    for (const CodeChip &c : codeChipsFor(ml)) {
        if (talq::codeChipHit(c.rect, canvasPos.x(), canvasPos.y())) {
            if (out) *out = c;
            return true;
        }
    }
    return false;
}

void ChatPainter::paintCodeChips(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    const QVector<CodeChip> chips = codeChipsFor(ml);
    if (chips.isEmpty())
        return;

    const bool rowHovered = (m_hoveredIndex >= 0 && m_hoveredIndex < m_layouts.size()
                             && m_layouts[m_hoveredIndex].messageId == ml.messageId);
    const PainterTheme::FloatingButtonColors col = m_theme.floatingButton();
    constexpr qreal kRingW = 1.5;

    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    for (const CodeChip &c : chips) {
        const CodeChipKey key{ml.messageId, c.blockIndex};
        const bool copied = (key == m_chipCopied);
        // Revealed with the row, like the hover bar; a chip that has just copied
        // stays up for its tick even if the pointer has moved on.
        if (!rowHovered && !copied)
            continue;
        const bool hover = (key == m_chipHover);

        const QRectF r(c.rect.x, c.rect.y + offsetY, c.rect.w, c.rect.h);

        // The same recipe as the jump control, for the same reason: this floats
        // over a code panel whose fill is codeBg, so the RING is what makes it
        // findable and what carries the hover state. The hover bar's hairline
        // divider is 1.1-1.7:1 on codeBg and cannot be reused here. Colours come
        // from floatingButton() so the conformance suite scores what is painted.
        p->setPen(QPen(hover ? col.ringHover : col.ring, kRingW));
        p->setBrush(hover ? col.fillHover : col.fill);
        p->drawEllipse(r.adjusted(kRingW / 2, kRingW / 2, -kRingW / 2, -kRingW / 2));

        // success (a tick) on bgSurface/bgHover is AA-scored (6.2-7.6:1).
        const QColor ink = copied ? m_theme.success
                                  : (hover ? col.glyphHover : col.glyph);
        VectorIcons::draw(*p, copied ? QStringLiteral("check") : QStringLiteral("copy"),
                          r.adjusted(4.5, 4.5, -4.5, -4.5), ink);
    }
    p->restore();
}

QString ChatPainter::codeBlockText(const MessageLayout &ml, int blockIndex) const
{
    if (!ml.bodyDoc || blockIndex < 0) return {};
    int ordinal = 0;
    for (QTextBlock b = ml.bodyDoc->begin(); b.isValid(); b = b.next()) {
        if (!talq::isCodeBlock(b)) continue;
        if (ordinal++ != blockIndex) continue;
        return talq::codeBlockPlainText(b);
    }
    return {};
}

void ChatPainter::copyCodeBlock(int messageId, int blockIndex)
{
    // By message id, not row index: rebuildAllLayouts may have replaced
    // m_layouts since the press.
    for (const MessageLayout &ml : m_layouts) {
        if (ml.messageId != messageId) continue;
        const QString text = codeBlockText(ml, blockIndex);
        if (text.isEmpty()) return;
        QApplication::clipboard()->setText(text);
        m_chipCopied = CodeChipKey{messageId, blockIndex};
        m_chipCopiedTimer->start();
        update();
        return;
    }
}

// ═══════════════════════════════════════════════════════
// Code-block sideways scroll
// ═══════════════════════════════════════════════════════

QVector<ChatPainter::CodeScroll> ChatPainter::codeScrollsFor(const MessageLayout &ml) const
{
    QVector<CodeScroll> out;
    // This runs for every painted row and every hit-test, and almost no message
    // has a <pre>: a string test first, before any walk of the document.
    if (!ml.bodyDoc || ml.bodyRect.isNull() || ml.isSystem
        || !ml.bodyHtml.contains(QLatin1String("<pre")))
        return out;

    int ordinal = 0;
    for (QTextBlock b = ml.bodyDoc->begin(); b.isValid(); b = b.next()) {
        if (!talq::isCodeBlock(b)) continue;
        // Every code block counts towards the ordinal, wrapped or not, so the
        // key is the copy chip's (message id, block index).
        const int index = ordinal++;
        if (!b.blockFormat().nonBreakableLines()) continue;
        const talq::CodePanel cp = talq::codeBlockPanel(b);
        if (!cp.scrolls) continue;

        CodeScroll s;
        s.blockIndex = index;
        s.blockPosition = b.position();
        s.panel = cp.panel.translated(ml.bodyRect.topLeft());
        s.maxOffset = talq::codeScrollMax(cp.contentWidth, cp.panel.width());
        s.offset = talq::clampCodeScroll(
            m_codeScrollX.value(qMakePair(ml.messageId, index), 0.0), s.maxOffset);
        s.bar = talq::layoutCodeScrollBar(s.panel.x(), s.panel.y(), s.panel.width(),
                                          s.panel.height(), cp.contentWidth, s.offset);
        out.append(s);
    }
    return out;
}

bool ChatPainter::codeScrollAt(const MessageLayout &ml, const QPointF &canvasPos,
                               CodeScroll *out) const
{
    for (const CodeScroll &s : codeScrollsFor(ml)) {
        // The panel and the strip under it that holds its scrollbar.
        if (s.panel.adjusted(0, 0, 0, talq::kCodeScrollStrip).contains(canvasPos)) {
            if (out) *out = s;
            return true;
        }
    }
    return false;
}

bool ChatPainter::findCodeScroll(int messageId, int blockIndex, CodeScroll *out) const
{
    for (const MessageLayout &ml : m_layouts) {
        if (ml.messageId != messageId) continue;
        for (const CodeScroll &s : codeScrollsFor(ml)) {
            if (s.blockIndex == blockIndex) {
                *out = s;
                return true;
            }
        }
        return false;
    }
    return false;
}

void ChatPainter::setCodeScroll(int messageId, const CodeScroll &s, qreal offset)
{
    const qreal v = talq::clampCodeScroll(offset, s.maxOffset);
    if (qAbs(v - s.offset) < 0.01)
        return;
    const QPair<int, int> key = qMakePair(messageId, s.blockIndex);
    if (v <= 0.0)
        m_codeScrollX.remove(key);
    else
        m_codeScrollX.insert(key, v);
    update();
    // The code moved under a pointer that did not: a link in it may have come
    // under, or gone from under, the pointer (a no-op mid-drag).
    refreshHoverFromCursor();
}

// A left press on a code block's scrollbar (x in widget = canvas coordinates:
// the chat never scrolls sideways itself). On the thumb it holds the thumb where
// it landed; on the bare track it first jumps the thumb's middle to the pointer.
void ChatPainter::beginCodeBarDrag(int messageId, int blockIndex, qreal x)
{
    CodeScroll s;
    if (!findCodeScroll(messageId, blockIndex, &s))
        return;
    m_codeBarDrag = CodeChipKey{messageId, blockIndex};
    m_codeBarGrab = talq::codeScrollGrabOffset(s.bar, x);
    if (!talq::codeScrollThumbHit(s.bar, x))
        setCodeScroll(messageId, s,
                      talq::codeScrollOffsetForThumb(s.bar, x - m_codeBarGrab, s.maxOffset));
    update();
}

// Over a code block that is scrolled sideways, the text under a point is
// `offset` further along its lines than the point is. Beside the panel (the copy
// chip's gutter) the lines go on, hidden: a caret is held at the panel's edge,
// so a drag past it selects up to what is visible, and anything that would be
// CLICKED there (a link) is no hit at all.
bool ChatPainter::bodyDocPoint(const MessageLayout &ml, const QPointF &canvasPos,
                               bool clampToPanel, QPointF *docPos) const
{
    QPointF local(canvasPos.x() - ml.bodyRect.x(), canvasPos.y() - ml.bodyRect.y());
    for (const CodeScroll &s : codeScrollsFor(ml)) {
        if (canvasPos.y() < s.panel.top() || canvasPos.y() > s.panel.bottom()
            || canvasPos.x() < s.panel.left())
            continue;
        qreal x = canvasPos.x();
        if (x > s.panel.right()) {
            if (!clampToPanel)
                return false;
            x = s.panel.right();
        }
        local.setX(x - ml.bodyRect.x() + s.offset);
        break;
    }
    *docPos = local;
    return true;
}

void ChatPainter::paintCodeScrollBars(QPainter *p, const MessageLayout &ml,
                                      const QVector<CodeScroll> &scrolls, qreal offsetY)
{
    if (scrolls.isEmpty())
        return;
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    p->setPen(Qt::NoPen);
    for (const CodeScroll &s : scrolls) {
        const talq::CodeScrollBar &b = s.bar;
        if (!b.visible) continue;
        const CodeChipKey key{ml.messageId, s.blockIndex};
        const bool active = (key == m_codeBarHover) || (key == m_codeBarDrag);
        const qreal r = b.h / 2.0;
        // The chat's own scrollbar recipe (textMuted at a low alpha). Always
        // drawn while the block overflows: the faint track says the line goes
        // on, the thumb how far along the view is.
        QColor track = m_theme.textMuted;
        track.setAlphaF(0.12f);
        p->setBrush(track);
        p->drawRoundedRect(QRectF(b.x, b.y + offsetY, b.w, b.h), r, r);
        QColor thumb = m_theme.textMuted;
        thumb.setAlphaF(active ? 0.6f : 0.35f);
        p->setBrush(thumb);
        p->drawRoundedRect(QRectF(b.thumbX, b.y + offsetY, b.thumbW, b.h), r, r);
    }
    p->restore();
}

void ChatPainter::enterSelectionMode(int firstMessageId)
{
    if (m_selectionMode) return;
    m_selectionMode = true;
    m_selectedIds.clear();
    m_selectedIds.insert(firstMessageId);
    m_hoveredIndex = -1;
    m_chipHover = {};
    emit selectionModeChanged(true);
    emit selectionChanged(1);
    update();
}

void ChatPainter::exitSelectionMode()
{
    if (!m_selectionMode) return;
    m_selectionMode = false;
    m_selectedIds.clear();
    emit selectionModeChanged(false);
    emit selectionChanged(0);
    update();
}

void ChatPainter::toggleMessageSelection(int messageId)
{
    if (m_selectedIds.contains(messageId))
        m_selectedIds.remove(messageId);
    else
        m_selectedIds.insert(messageId);

    if (m_selectedIds.isEmpty()) {
        exitSelectionMode();
        return;
    }

    emit selectionChanged(m_selectedIds.size());
    update();
}

bool ChatPainter::allSelectedOwn() const
{
    for (const auto &ml : m_layouts) {
        if (m_selectedIds.contains(ml.messageId) && !ml.isOwn)
            return false;
    }
    return !m_selectedIds.isEmpty();
}

QVector<QVariantMap> ChatPainter::selectedMessages() const
{
    QVector<QVariantMap> result;
    for (const auto &ml : m_layouts) {
        if (m_selectedIds.contains(ml.messageId))
            result.append(variantMapFromLayout(ml));
    }
    return result;
}

QVariantMap ChatPainter::messageAt(qreal x, qreal y)
{
    qreal canvasY = y + m_scrollY;
    // The photo under the point when it is in an album: that one message's menu.
    int idx = rowAt(QPointF(x, canvasY));
    if (idx < 0 || idx >= m_layouts.size()) return {};
    return variantMapFromLayout(m_layouts[idx]);
}

QVariantMap ChatPainter::variantMapFromLayout(const MessageLayout &ml) const
{
    return {
        {"messageId", ml.messageId},
        {"isOwn", ml.isOwn},
        {"actorName", ml.actorName},
        {"messageText", ml.bodyHtml},
        {"sticker", ml.sticker},
        {"timeString", ml.timeString},
        // Seconds since the epoch. timeString is "HH:mm" only; anything that
        // writes a message out of the app (the selection bar's Copy) needs the
        // day as well -- see talq::copiedMessageHeader.
        {"timestamp", ml.timestamp},
        {"hasFile", ml.hasFile},
        {"isVoiceMessage", ml.isVoiceMessage},
        {"fileId", ml.fileId},
        {"fileName", ml.fileName},
        {"filePath", ml.filePath},
        {"filePermissions", ml.filePermissions},
        {"transcriptEligible", transcriptEligible(ml)},
        {"fileMime", ml.fileMime},
        {"fileHideDownload", ml.fileHideDownload},
    };
}

// An own message that did not send. Its status area (the warning glyph and the
// time beside it) is the one place to act on it: Retry now / Discard. The target
// is wider than the drawn glyph, which is ~12 px. Only a pending temp (negative
// id) can be here -- a delivered message has a server id and a different menu.
static bool isRetryTarget(const MessageLayout &ml, const QPointF &canvasPos)
{
    return ml.isOwn && !ml.isSystem && ml.messageId < 0
        && ml.sendStatus == QLatin1String("failed")
        && !ml.timeRect.isNull()
        && ml.timeRect.adjusted(-10, -6, 10, 6).contains(canvasPos);
}

QString ChatPainter::hitTestAt(qreal x, qreal y)
{
    // The jump-to-bottom control is anchored to the VIEWPORT, not to a message
    // row, so it is tested first and BEFORE the canvas conversion below, which
    // returns {} for any point with no row under it. It also floats over rows
    // and has to win over whatever they contain.
    if (talq::jumpToBottomHit(jumpToBottomLayout(), x, y))
        return QStringLiteral("jumpbottom");

    // All rects in m_layouts are canvas-absolute (y starts at startY which is cumulative)
    QPointF canvasPos(x, y + m_scrollY);
    int idx = rowAt(canvasPos);
    if (idx < 0 || idx >= m_layouts.size()) return {};

    const auto &ml = m_layouts[idx];

    // An unsent message: click its warning to retry or discard it.
    if (isRetryTarget(ml, canvasPos))
        return QStringLiteral("retry:%1").arg(ml.messageId);

    // Hover bar buttons — check regardless of hover index (hover may clear during click)
    if (!ml.isSystem && ml.sendStatus != QLatin1String("sending")
        && ml.sendStatus != QLatin1String("failed") && ml.messageId > 0) {
        QRectF replyR = hoverBarReplyRect(ml);
        if (!ml.isOwn) {
            QRectF reactR = hoverBarReactRect(ml);
            if (reactR.contains(canvasPos))
                return QStringLiteral("react:%1").arg(ml.messageId);
        }
        if (replyR.contains(canvasPos))
            return QStringLiteral("reply:%1").arg(ml.messageId);
    }

    // Reply quote -> jump to the message being replied to. Checked after the
    // hover bar, which floats over the top of the bubble where the quote sits
    // and must keep winning that overlap.
    if (ml.replyToId > 0 && !ml.quoteRect.isNull() && ml.quoteRect.contains(canvasPos))
        return QStringLiteral("jumpto:%1").arg(ml.replyToId);

    // Code-block copy chip. It sits INSIDE the body, so it must be tested before
    // the link below: linkify runs after markdown (Message.cpp), so a <pre> can
    // contain an <a> exactly where the chip is drawn, and the chip is on top.
    // By geometry, like the hover bar above, not gated on the hover index --
    // hover may clear between a press and its release.
    {
        CodeChip chip;
        if (codeChipAt(ml, canvasPos, &chip))
            return QStringLiteral("codecopy:%1:%2").arg(ml.messageId).arg(chip.blockIndex);
    }

    // A wide code block's sideways scrollbar, in the strip under its panel. A
    // control drawn over the message like the chip, and claimed in
    // mousePressEvent the same way. Any message row, an unsent one included (its
    // block scrolls like any other); not in whole-message selection, where a
    // click selects the row.
    if (!m_selectionMode) {
        for (const CodeScroll &s : codeScrollsFor(ml)) {
            if (talq::codeScrollBarHit(s.bar, canvasPos.x(), canvasPos.y()))
                return QStringLiteral("codescroll:%1:%2").arg(ml.messageId).arg(s.blockIndex);
        }
    }

    // Task-list box in an own, still editable message: tick / untick it.
    // Integers only (message id, the renderer's box number, the state seen).
    {
        int box = -1;
        bool checked = false;
        if (taskBoxAt(ml, canvasPos, &box, &checked))
            return QStringLiteral("task:%1:%2:%3").arg(ml.messageId).arg(box).arg(checked ? 1 : 0);
    }

    // Link-preview card -> the address the sender typed. It goes out as a plain
    // "link:" token, so the one http/https check at dispatch covers it and a card
    // can never open anything a bare link in the same message could not.
    for (const auto &card : ml.linkCards) {
        if (card.rect.contains(canvasPos))
            return QStringLiteral("link:") + card.url;
    }

    // Link
    QString link = hitTestLink(ml, canvasPos);
    if (!link.isEmpty()) return QStringLiteral("link:") + link;

    // Poll card. Checked BEFORE the file/reaction hits because a poll row has
    // neither, and a poll must always be reachable by a plain click.
    if (ml.pollId > 0 && !ml.pollRect.isNull() && ml.pollRect.contains(canvasPos))
        return QStringLiteral("poll:%1").arg(ml.pollId);

    if (transcriptEligible(ml) && ml.transcriptBarRect.contains(canvasPos)) {
        const auto view = m_transcripts->lookup(talq::transcript::customId(m_model->conversationToken(), ml.messageId));
        QString action;
        switch (view.state) {
        case VoiceTranscriptService::State::Idle: action = QStringLiteral("start"); break;
        case VoiceTranscriptService::State::Working: action = QStringLiteral("cancel"); break;
        case VoiceTranscriptService::State::Failed: action = QStringLiteral("retry"); break;
        case VoiceTranscriptService::State::Done:
            if (transcriptActionRect(ml, QStringLiteral("again")).contains(canvasPos))
                action = QStringLiteral("again");
            else action = view.collapsed ? QStringLiteral("show") : QStringLiteral("hide");
            break;
        }
        if (!action.isEmpty() && transcriptActionRect(ml, action).contains(canvasPos))
            return QStringLiteral("transcribe:%1:%2").arg(ml.messageId).arg(action);
    }

    // File — include MIME for image detection
    if (ml.hasFile && !ml.fileRect.isNull() && ml.fileRect.contains(canvasPos)) {
        if (ml.fileMime.startsWith(QLatin1String("audio/"))) {
            // Which part of the card the click landed on decides what it means
            // (voiceCardRects, the geometry the painter draws): the speed chip
            // steps the speed, the waveform seeks, anywhere else on the card
            // plays or pauses.
            const VoiceCardRects r = voiceCardRects(ml.fileRect);
            if (r.speed.adjusted(-4, -6, 4, 6).contains(canvasPos))
                return QStringLiteral("voicespeed:%1").arg(ml.messageId);
            const bool onTrack = canvasPos.x() >= r.wave.left() && canvasPos.x() <= r.wave.right()
                && canvasPos.y() < r.meta.top();
            const double frac = onTrack ? waveFraction(r, canvasPos.x()) : 0.0;
            // PERMILLE, as an integer. Formatting the fraction with
            // arg(double) emits the DEFAULT LOCALE's decimal separator, while
            // toDouble() on the other side only ever accepts a point -- so on
            // any comma-decimal locale "0,42" parsed back as 0 and every seek
            // jumped to the start of the clip. The file name is last: it may
            // hold a colon.
            return QStringLiteral("audio:%1:%2:%3:%4:%5")
                .arg(ml.messageId).arg(ml.fileId).arg(qRound(frac * 1000.0))
                .arg(onTrack ? 1 : 0).arg(ml.fileName);
        }
        // The message too: the same file can be in the chat twice (sent again,
        // forwarded), and an album photo opens the album of the one clicked.
        return QStringLiteral("file:%1:%2:%3:%4").arg(ml.messageId).arg(ml.fileId)
            .arg(ml.fileMime, ml.fileName);
    }

    // A sticker -> large.
    if (!ml.sticker.isEmpty() && ml.stickerRect.contains(canvasPos))
        return QStringLiteral("sticker:") + ml.sticker;

    // Reaction
    if (!ml.reactions.isEmpty() && !ml.reactBarRect.isNull()) {
        QString emoji = hitTestReaction(ml, canvasPos);
        if (!emoji.isEmpty())
            return QStringLiteral("reaction:%1:%2").arg(ml.messageId).arg(emoji);
    }

    // Avatar -> the person card. Checked LAST on purpose: the avatar sits at
    // x in [12,48], left of bubbleLeft, so it overlaps nothing today -- and
    // being last means it still cannot steal a hit if something later grows
    // into that column.
    //
    // Only the first message of a run has a non-null avatarRect (the grouping
    // rule above), so a burst of five messages from one colleague offers one
    // target rather than five. The token carries the messageId, NOT the
    // actorId: an actorId is a free-form server string, the file: token above
    // already shows colon-splitting is fragile, and a bot's id can contain a
    // '/'. The actor is resolved from m_layouts at dispatch time.
    if (!ml.isSystem && !ml.avatarRect.isNull() && ml.avatarRect.contains(canvasPos))
        return QStringLiteral("avatar:%1").arg(ml.messageId);

    return {};
}

void ChatPainter::setHoveredPos(qreal x, qreal y)
{
    QPointF canvasPos(x, y + m_scrollY);
    int idx = rowAt(canvasPos);

    // The jump-to-bottom control floats over the rows: it has its own hover
    // state, and hovering it must not raise the hover bar of the message
    // behind it.
    const bool onJump = talq::jumpToBottomHit(jumpToBottomLayout(), x, y);
    if (onJump != m_jumpHover) {
        m_jumpHover = onJump;
        update();
    }
    if (onJump)
        idx = -1;

    // Don't hover system messages or sending/failed messages
    if (idx >= 0 && idx < m_layouts.size()) {
        const auto &ml = m_layouts[idx];
        if (ml.isSystem || ml.sendStatus == QLatin1String("sending")
            || ml.sendStatus == QLatin1String("failed"))
            idx = -1;
    }

    if (idx != m_hoveredIndex) {
        m_hoveredIndex = idx;
        emit hoveredIndexChanged();
        update();
    }

    // Resting on a reaction pill: start fetching who reacted now, so the list is
    // usually there by the time the tooltip opens. Hover only -- never paint.
    if (idx >= 0 && idx < m_layouts.size())
        observeReactionHover(m_layouts[idx], canvasPos);

    // Which code chip, if any, is under the pointer. Only a row that is hovered
    // can own one (idx was set to -1 above for system / unsent rows and under
    // the jump control), which keeps this in step with what paintCodeChips shows.
    CodeChipKey chipKey;
    if (idx >= 0 && idx < m_layouts.size()) {
        CodeChip chip;
        if (codeChipAt(m_layouts[idx], canvasPos, &chip))
            chipKey = CodeChipKey{m_layouts[idx].messageId, chip.blockIndex};
    }
    if (!(chipKey == m_chipHover)) {
        m_chipHover = chipKey;
        update();
    }

    // Which code block's scrollbar, if any, is under the pointer: it is drawn
    // stronger. Taken from the row under the pointer itself, not the hovered
    // index above, which is -1 on an unsent row whose block still scrolls.
    CodeChipKey barKey;
    if (!m_selectionMode && !onJump) {
        const int row = rowAt(canvasPos);
        if (row >= 0 && row < m_layouts.size()) {
            for (const CodeScroll &s : codeScrollsFor(m_layouts[row])) {
                if (talq::codeScrollBarHit(s.bar, canvasPos.x(), canvasPos.y())) {
                    barKey = CodeChipKey{m_layouts[row].messageId, s.blockIndex};
                    break;
                }
            }
        }
    }
    if (!(barKey == m_codeBarHover)) {
        m_codeBarHover = barKey;
        update();
    }
}

// The pointer has left the widget: nothing is hovered.
//
// This is NOT setHoveredPos(-1, -1). That maps the point to canvas y
// -1 + m_scrollY, which is a REAL row as soon as the view is scrolled by more
// than a pixel, so the row at the top edge stayed "hovered" and kept its hover
// bar (and now its code chips) painted after the pointer was gone.
void ChatPainter::clearHover()
{
    bool changed = false;
    if (m_jumpHover) { m_jumpHover = false; changed = true; }
    if (m_hoveredIndex != -1) {
        m_hoveredIndex = -1;
        emit hoveredIndexChanged();
        changed = true;
    }
    if (m_chipHover.valid()) { m_chipHover = {}; changed = true; }
    if (m_codeBarHover.valid()) { m_codeBarHover = {}; changed = true; }
    if (changed) update();
}

// Re-derive hover and the cursor from where the pointer actually is, after the
// CONTENT moved (a scroll by any route, a layout rebuild). Not mid-gesture: a
// drag, a scrollbar grab or a held button owns the pointer, and the next move
// event settles hover itself. A no-op when the pointer is not over the chat.
void ChatPainter::refreshHoverFromCursor()
{
    if (m_dragging || m_draggingScrollbar || m_jumpPressed || m_chipPressed.valid()
        || m_codeBarDrag.valid() || m_voiceDrag.valid() || !underMouse())
        return;
    updateHoverAt(mapFromGlobal(QCursor::pos()));
}

// Hover state and cursor shape for a pointer at `pos` (widget coordinates).
// Shared by mouseMoveEvent and wheelEvent: a wheel scroll moves the rows under a
// stationary pointer, and without this the hover bar, the code chips and the
// cursor stayed on whatever row used to be there until the mouse next moved.
void ChatPainter::updateHoverAt(const QPointF &pos)
{
    if (m_selectionMode) {
        setCursor(Qt::ArrowCursor);
        return;
    }
    setHoveredPos(pos.x(), pos.y());
    const QPointF canvasPos(pos.x(), pos.y() + m_scrollY);
    const int idx = rowAt(canvasPos);

    // IBeam cursor over body text, pointing hand over links
    const QString hit = hitTestAt(pos.x(), pos.y());
    if (hit.startsWith(QLatin1String("codescroll:")))
        setCursor(Qt::ArrowCursor);   // a scrollbar, not a link
    else if (!hit.isEmpty())
        setCursor(Qt::PointingHandCursor);
    else if (isOnBodyText(canvasPos, idx))
        setCursor(Qt::IBeamCursor);
    else
        setCursor(Qt::ArrowCursor);
}

// ═══════════════════════════════════════════════════════
// Layout rebuild
// ═══════════════════════════════════════════════════════

// Build a per-message cache key from every input that affects this message's
// computed layout. If two rebuilds produce the same key for a given messageId,
// the cached MessageLayout can be reused (with a y-translation) instead of
// re-running QTextDocument::setHtml + grapheme scan.
static QString makeLayoutCacheKey(QAbstractListModel *model, int modelRow,
                                  qreal width, qreal fontScale, bool darkMode,
                                  const QString &myUserId,
                                  const QString &prevActorId, qint64 prevTimestamp,
                                  bool prevIsSystem, qreal aspect,
                                  const QString &previewSig, const QString &transcriptSig)
{
    auto idx = model->index(modelRow);
    auto get = [&](int role) { return model->data(idx, role); };

    // Note: IsReadRole and SendStatusRole are intentionally absent — they
    // don't affect any rect or text geometry, only paint colors/icons.
    return QString::number(qint64(width * 10)) + '|'
        + QString::number(qint64(fontScale * 1000)) + '|'
        + (darkMode ? '1' : '0') + '|'
        + myUserId + '|'
        + prevActorId + '|'
        + QString::number(prevTimestamp) + '|'
        + (prevIsSystem ? '1' : '0') + '|'
        + QString::number(qint64(aspect * 1000)) + '|'
        // Which link-preview cards the row has room for, and what is in them.
        // Without it a card arriving would find the cached layout still valid.
        + previewSig + '|' + transcriptSig + '|'
        + get(MessageListModel::MessageTextRole).toString() + '|'
        + (get(MessageListModel::IsSystemRole).toBool() ? '1' : '0') + '|'
        + (get(MessageListModel::ShowDateSeparatorRole).toBool() ? '1' : '0') + '|'
        + get(MessageListModel::DateStringRole).toString() + '|'
        + get(MessageListModel::ActorNameRole).toString() + '|'
        + get(MessageListModel::ActorIdRole).toString() + '|'
        + get(MessageListModel::TimeStringRole).toString() + '|'
        + QString::number(get(MessageListModel::LastEditTimestampRole).toLongLong()) + '|'
        + get(MessageListModel::ReplyToAuthorRole).toString() + '|'
        + get(MessageListModel::ReplyToTextRole).toString() + '|'
        + talq::stickers::keyFromReference(get(MessageListModel::ReplyToReferenceRole).toString()) + '|'
        + get(MessageListModel::ReactionsRole).toString() + '|'
        // The pill tint is baked into the cached layout from reactionsSelf; without it in the key a
        // change of ONLY the user's own set (another device, a stale record corrected) repainted
        // the old tint from the cache.
        + get(MessageListModel::ReactionsSelfRole).toStringList().join(QChar(0x1F)) + '|'
        + (get(MessageListModel::HasFileRole).toBool() ? '1' : '0') + '|'
        + get(MessageListModel::FileNameRole).toString() + '|'
        + QString::number(get(MessageListModel::FileIdRole).toInt()) + '|'
        + QString::number(get(MessageListModel::FilePermissionsRole).toInt()) + '|'
        + get(MessageListModel::MessageTypeRole).toString() + '|'
        + talq::stickers::keyFromReference(get(MessageListModel::ReferenceIdRole).toString()) + '|'
        + get(MessageListModel::SendStatusRole).toString() + '|'
        + get(MessageListModel::FileMimeRole).toString() + '|'
        // A video with a server preview is laid out as a poster, one without as a pill.
        + (get(MessageListModel::FilePreviewRole).toString().isEmpty() ? '0' : '1');
}

// Translate every absolute rect inside `ml` by `dy` so a cached layout can
// slide to a new vertical position without re-running computeLayout.
static void translateLayoutY(MessageLayout &ml, qreal dy)
{
    if (qFuzzyIsNull(dy)) return;
    ml.totalY += dy;
    ml.dateSepRect.translate(0, dy);
    ml.dateSepTextRect.translate(0, dy);
    ml.unreadSepRect.translate(0, dy);
    ml.avatarRect.translate(0, dy);
    ml.nameRect.translate(0, dy);
    ml.bodyRect.translate(0, dy);
    ml.bubbleRect.translate(0, dy);
    ml.stickerRect.translate(0, dy);
    ml.timeRect.translate(0, dy);
    ml.quoteRect.translate(0, dy);
    ml.fileRect.translate(0, dy);
    ml.transcriptBarRect.translate(0, dy);
    ml.transcriptWellRect.translate(0, dy);
    ml.pollRect.translate(0, dy);
    ml.reactBarRect.translate(0, dy);
    ml.albumRect.translate(0, dy);
    for (auto &c : ml.linkCards)
        c.rect.translate(0, dy);
}

void ChatPainter::rebuildAllLayouts()
{
    QElapsedTimer timer;
    if (TalqLog::g_verbose) timer.start();

    // Preserve scroll position when older messages are prepended at the top
    // (model appends at end; layouts reverse model, so older = top).
    qreal preH = m_contentHeight;
    // What the view starts on, for the "content grew" rule at the end; taken
    // before the rows go, and only when that rule can run.
    const ViewAnchor anchor = (m_keepAnchorRebuild || atBottom() || m_forcePinBottom)
        ? ViewAnchor() : viewAnchor();
    // The newest message the last pass showed: what this one shows above it has
    // just come in (m_watchedArrivals, after the layout pass).
    int prevNewestId = 0;
    for (int k = int(m_layouts.size()) - 1; k >= 0; --k) {
        if (m_layouts[k].messageId > 0) {
            prevNewestId = m_layouts[k].messageId;
            break;
        }
    }
    m_layouts.clear();

    if (!m_model || m_model->rowCount() == 0 || width() <= 0) {
        qreal oldH = m_contentHeight;
        m_contentHeight = 0;
        if (!qFuzzyCompare(oldH, m_contentHeight))
            emit contentHeightChanged();
        update();
        return;
    }

    int count = m_model->rowCount();
    m_layouts.reserve(count);

    qreal y = PainterTheme::spacingNormal; // top margin
    QString prevActorId;
    qint64 prevTimestamp = 0;
    bool prevIsSystem = false;

    // Find the first layout position (oldest-first iteration) whose message.id
    // exceeds the unread boundary. If none, or the user has dismissed the
    // divider by scrolling past it, no separator is drawn.
    int firstUnreadLayoutIdx = -1;
    if (!m_unreadSepDismissed) {
        for (int i = 0; i < count; ++i) {
            int modelRow = count - 1 - i;
            auto mi = m_model->index(modelRow);
            int id = m_model->data(mi, MessageListModel::IdRole).toInt();
            if (id <= m_unreadBoundary) continue;
            // Skip system rows (call started/ended, joins/leaves, etc.) — they
            // are not "messages you haven't read", so the New-messages divider
            // must anchor on the first genuine unread message, never above a
            // call event. If the only new rows are system events, no divider
            // shows at all (firstUnreadLayoutIdx stays -1).
            if (m_model->data(mi, MessageListModel::IsSystemRole).toBool())
                continue;
            // Nor above the user's own message (one written on another device can lie past the
            // read marker): it is never "new" to them. Only own rows new: no divider.
            if (talq::isOwnActor(m_model->data(mi, MessageListModel::ActorTypeRole).toString(),
                                 m_model->data(mi, MessageListModel::ActorIdRole).toString(), m_myUserId))
                continue;
            firstUnreadLayoutIdx = i;
            break;
        }
    }

    // Albums (core/AlbumLogic.h): runs of photos and videos drawn as one grid.
    // Worked out over the whole view before the layout pass, because the first
    // row of a run lays out the rows after it. A run never spans the "New
    // messages" line or a new day: the line stays above the message it is for.
    // Nor where the line WAS while this chat has been open (m_albumSplitIds,
    // rememberUnreadSplit): the line going away must not merge two albums
    // under the reader.
    QVector<int> albumLen(count, 0);   // at a run's first layout index: its row count
    {
        QVector<talq::album::Item> items;
        items.reserve(count);
        for (int i = 0; i < count; ++i) {
            const auto mi = m_model->index(count - 1 - i);
            talq::album::Item it;
            if (!m_model->data(mi, MessageListModel::IsSystemRole).toBool())
                it.media = static_cast<talq::album::Media>(
                    m_model->data(mi, MessageListModel::AlbumMediaRole).toInt());
            // Only a picture or a video can be in an album: any other row just ends
            // a run, and nothing more about it is read (this runs on every rebuild).
            if (it.media != talq::album::Media::None) {
                it.id = m_model->data(mi, MessageListModel::IdRole).toInt();
                it.actor = m_model->data(mi, MessageListModel::ActorTypeRole).toString()
                    + QLatin1Char('/') + m_model->data(mi, MessageListModel::ActorIdRole).toString();
                // Only a topic's messages carry a thread id (Message::fromJson reads it
                // when isThread), so General's photos all compare 0.
                it.threadId = m_model->data(mi, MessageListModel::ThreadIdRole).toInt();
                it.timestamp = m_model->data(mi, MessageListModel::TimestampRole).toLongLong();
                it.reply = m_model->data(mi, MessageListModel::ReplyToIdRole).toInt() > 0;
                it.deleted = m_model->data(mi, MessageListModel::MessageTypeRole).toString()
                    == QLatin1String("comment_deleted");
                it.lineAbove = i == firstUnreadLayoutIdx || m_albumSplitIds.contains(it.id)
                    || m_model->data(mi, MessageListModel::ShowDateSeparatorRole).toBool();
            }
            items.append(it);
        }
        for (const talq::album::Run &run : talq::album::findAlbums(items))
            albumLen[run.first] = run.count;
    }

    QSet<int> liveIds;
    QSet<int> liveFiles;    // every file a row of this pass shows (m_albumAspect is trimmed to it)
    QSet<int> albumHeads;   // the first message of every album laid out (m_albumLayoutCache)
    int cacheHits = 0;

    // Model is newest-first. We iterate oldest-first: row (count-1) down to row 0.
    for (int i = 0; i < count; ++i) {
        int modelRow = count - 1 - i;
        auto idx = m_model->index(modelRow);

        // An album: all its rows at once. Not from the rows' cache (a row's tile
        // depends on the other photos of the run, which no row's key describes)
        // but from the albums' own, keyed on every row's key in order with its
        // id and file: an album whose photos, caption, reactions and preview
        // shapes are all as they were is not laid out again, and its caption
        // document is not rebuilt.
        if (albumLen.at(i) >= talq::album::kMinItems) {
            const int n = albumLen.at(i);
            QVector<int> rows;
            QVector<qreal> aspects;
            QString runKey;
            int headId = 0;
            for (int k = 0; k < n; ++k) {
                const int r = count - 1 - (i + k);
                const auto mk = m_model->index(r);
                const int rowId = m_model->data(mk, MessageListModel::IdRole).toInt();
                const int rowFile = m_model->data(mk, MessageListModel::FileIdRole).toInt();
                // Its own map first: the preview cache's eviction drops
                // m_previewAspect with the bytes, and an album that forgot a
                // shape went back to square tiles and changed shape on screen.
                const qreal rowAspect =
                    m_albumAspect.value(rowFile, m_previewAspect.value(rowFile, 0.0));
                if (k == 0)
                    headId = rowId;
                rows.append(r);
                liveIds.insert(rowId);
                liveFiles.insert(rowFile);
                aspects.append(rowAspect);
                // Only the first row is grouped with what comes before the album
                // (computeAlbumLayout), so only its key carries that. No link-card
                // signature: an album draws no cards.
                runKey += QString::number(rowId) + QLatin1Char('/') + QString::number(rowFile)
                    + QLatin1Char('|')
                    + makeLayoutCacheKey(m_model, r, width(), m_fontScale, m_darkMode, m_myUserId,
                                         k == 0 ? prevActorId : QString(),
                                         k == 0 ? prevTimestamp : 0,
                                         k == 0 && prevIsSystem, rowAspect, QString(), QString())
                    + QChar(0x1E);
            }
            albumHeads.insert(headId);
            const bool sepRow = (i == firstUnreadLayoutIdx);
            const qreal sepY = y;
            if (sepRow)
                y += PainterTheme::unreadSepHeight;
            QVector<MessageLayout> album;
            const auto cached = m_albumLayoutCache.constFind(headId);
            if (cached != m_albumLayoutCache.constEnd() && cached->first == runKey
                && cached->second.size() == n) {
                album = cached->second;
                const qreal dy = y - album.at(0).totalY;
                for (int k = 0; k < n; ++k) {
                    MessageLayout &ml = album[k];
                    translateLayoutY(ml, dy);
                    // Not in the key, so read again: the row moves in the model as
                    // messages arrive, and the read tick and the send state are
                    // paint-only (onDataChanged patches them on the rows on screen,
                    // never in this cache).
                    const auto mk = m_model->index(rows.at(k));
                    ml.modelRow = rows.at(k);
                    ml.isRead = m_model->data(mk, MessageListModel::IsReadRole).toBool();
                    ml.sendStatus = m_model->data(mk, MessageListModel::SendStatusRole).toString();
                }
                cacheHits += n;
            } else {
                album = LayoutEngine::computeAlbumLayout(
                    m_model, rows, width(), m_theme, y,
                    m_myUserId, prevActorId, prevTimestamp, prevIsSystem, aspects);
                // Kept without the "New messages" line: that is added below, to
                // this pass's copy only.
                m_albumLayoutCache.insert(headId, qMakePair(runKey, album));
            }
            if (sepRow) {
                MessageLayout &head = album[0];
                head.showUnreadSep = true;
                head.unreadSepRect = QRectF(PainterTheme::spacingNormal, sepY,
                                            width() - 2 * PainterTheme::spacingNormal,
                                            qreal(PainterTheme::unreadSepHeight));
                head.totalY = sepY;
                head.totalHeight += PainterTheme::unreadSepHeight;
            }
            y += album.at(0).totalHeight;   // the other rows take none
            for (const MessageLayout &ml : album)
                m_layouts.append(ml);

            const auto lastIdx = m_model->index(rows.last());
            prevActorId = m_model->data(lastIdx, MessageListModel::ActorIdRole).toString();
            prevTimestamp = m_model->data(lastIdx, MessageListModel::TimestampRole).toLongLong();
            prevIsSystem = false;
            i += n - 1;
            continue;
        }

        int messageId = m_model->data(idx, MessageListModel::IdRole).toInt();
        liveIds.insert(messageId);

        // Look up actual image aspect ratio if cached
        int fileId = m_model->data(idx, MessageListModel::FileIdRole).toInt();
        // A lone photo too: it becomes an album tile when the next photo comes,
        // and its shape must outlive the preview's eviction from then on.
        if (fileId > 0)
            liveFiles.insert(fileId);
        qreal aspect = m_previewAspect.value(fileId, 0.0);  // 0 = unknown, show compact placeholder
        bool isUnreadSepRow = (i == firstUnreadLayoutIdx);

        // Link-preview cards the server has answered for. Empty for the great
        // majority of rows, which then lay out exactly as before.
        QVector<talq::linkpreview::ReadyCard> linkCards;
        QString previewSig;
        {
            const QStringList urls =
                m_model->data(idx, MessageListModel::LinkPreviewUrlsRole).toStringList();
            if (!urls.isEmpty()) {
                linkCards = m_linkPreviews->readyCards(urls);
                previewSig = m_linkPreviews->signatureFor(urls);
            }
        }

        LayoutEngine::RowView transcriptView;
        QString transcriptSig;
        if (m_transcripts->available() && !m_federatedRoom && messageId > 0 && fileId > 0
            && m_model->data(idx, MessageListModel::MessageTypeRole).toString() == QLatin1String("voice-message")
            && !m_model->data(idx, MessageListModel::IsSystemRole).toBool()
            && m_model->data(idx, MessageListModel::SendStatusRole).toString() != QLatin1String("sending")
            && m_model->data(idx, MessageListModel::SendStatusRole).toString() != QLatin1String("failed")) {
            transcriptView.bar = true;
            const auto view = m_transcripts->lookup(talq::transcript::customId(m_model->conversationToken(), messageId));
            // The text stays while "Transcribe again" runs and after it fails.
            transcriptView.showText = !view.collapsed && view.hasResult;
            transcriptView.text = view.text.isEmpty() && view.hasResult
                ? tr("No speech was recognised.") : view.text;
            transcriptSig = QStringLiteral("1:%1:%2:%3")
                .arg(transcriptView.showText ? 1 : 0)
                .arg(qHash(transcriptView.text))
                .arg(transcriptView.text.size());
        }

        MessageLayout ml;
        bool cacheHit = false;

        // Cache lookup. The unread-separator row is not cached: it shifts
        // totalY off the bubble's startY in a way that's awkward to translate
        // and there's at most one such row per rebuild. Also skip caching for
        // not-yet-acked synthetic rows (messageId <= 0) since they have no
        // stable identity.
        QString key;
        if (!isUnreadSepRow && messageId > 0) {
            key = makeLayoutCacheKey(m_model, modelRow, width(), m_fontScale,
                                     m_darkMode, m_myUserId,
                                     prevActorId, prevTimestamp, prevIsSystem, aspect,
                                     previewSig, transcriptSig);
            auto it = m_layoutCache.constFind(messageId);
            if (it != m_layoutCache.constEnd() && it->first == key) {
                ml = it->second;
                translateLayoutY(ml, y - ml.totalY);
                cacheHit = true;
                ++cacheHits;
            }
        }

        if (!cacheHit) {
            // Cache miss (or sep row, or synthetic row) — compute fresh.
            qreal sepY = 0;
            if (isUnreadSepRow) {
                sepY = y;
                y += PainterTheme::unreadSepHeight;
            }

            ml = LayoutEngine::computeLayout(
                m_model, modelRow, width(), m_theme, y,
                m_myUserId, prevActorId, prevTimestamp, prevIsSystem, aspect,
                linkCards, transcriptView
            );

            if (isUnreadSepRow) {
                ml.showUnreadSep = true;
                ml.unreadSepRect = QRectF(PainterTheme::spacingNormal, sepY,
                                          width() - 2 * PainterTheme::spacingNormal,
                                          qreal(PainterTheme::unreadSepHeight));
                ml.totalY = sepY;
                ml.totalHeight += PainterTheme::unreadSepHeight;
            } else if (messageId > 0) {
                m_layoutCache.insert(messageId, qMakePair(key, ml));
            }
        }

        // Update prev for next iteration
        prevActorId = m_model->data(idx, MessageListModel::ActorIdRole).toString();
        prevTimestamp = m_model->data(idx, MessageListModel::TimestampRole).toLongLong();
        prevIsSystem = m_model->data(idx, MessageListModel::IsSystemRole).toBool();

        y += ml.totalHeight;
        m_layouts.append(ml);
    }

    // A code block's sideways offset is kept only while its message is here.
    for (auto it = m_codeScrollX.begin(); it != m_codeScrollX.end();) {
        if (!liveIds.contains(it.key().first))
            it = m_codeScrollX.erase(it);
        else
            ++it;
    }

    // Trim cache: drop entries for messages that are no longer in the model.
    if (m_layoutCache.size() > liveIds.size()) {
        for (auto it = m_layoutCache.begin(); it != m_layoutCache.end();) {
            if (!liveIds.contains(it.key()))
                it = m_layoutCache.erase(it);
            else
                ++it;
        }
    }
    // ...and albums that were not laid out this time (gone, or no longer starting
    // at that photo).
    for (auto it = m_albumLayoutCache.begin(); it != m_albumLayoutCache.end();) {
        if (!albumHeads.contains(it.key()))
            it = m_albumLayoutCache.erase(it);
        else
            ++it;
    }
    // ...and the shapes of files no row shows any more. m_albumAspect outlives
    // the preview cache on purpose, and a switch of topic or the model's 600-row
    // trim (photos paged back to, then a new message) leaves the chat open, so
    // nothing else bounds it. Not by size against liveFiles, as the row cache
    // is: the map can be smaller than the files shown and still hold stale ones.
    for (auto it = m_albumAspect.begin(); it != m_albumAspect.end();) {
        if (!liveFiles.contains(it.key()))
            it = m_albumAspect.erase(it);
        else
            ++it;
    }

    // Messages that came in just now while TalQ is in front, the state markAsRead
    // itself waits for: each one's read is on its way, so the "New messages" line
    // above it goes in a moment (rememberUnreadSplit lets that split go). By what
    // was laid out, whatever brought it (a poll inserts, a refresh resets). Not
    // after an empty pass (a chat or a topic opening: what it loads was there
    // before), nor up to what the room had when the chat opened (m_openFloorId:
    // its first fetch brings those in after the cache).
    if (prevNewestId > 0 && QGuiApplication::applicationState() == Qt::ApplicationActive) {
        for (int k = int(m_layouts.size()) - 1; k >= 0; --k) {
            const int id = m_layouts[k].messageId;
            if (id <= 0)
                continue;               // still being sent
            if (id <= prevNewestId)
                break;
            if (id > m_openFloorId)
                m_watchedArrivals.insert(id);
        }
    }

    y += PainterTheme::spacingLarge; // bottom margin

    bool wasAtBottom = atBottom();
    qreal oldH = m_contentHeight;
    m_contentHeight = y;

    // If content grew at the top (older history loaded) and we weren't at the bottom,
    // shift scrollY by the delta so the user's viewport stays anchored to the same messages.
    // (Not for a link-preview card arriving: that grows a row wherever it is, and
    // rebuildKeepingAnchor() re-pins the row the reader is on instead.)
    // When the view starts on a photo of an album, or on one that has just joined
    // an album, it is put back on that photo's tile instead: the album itself can
    // have changed shape, so not all the growth is above the view, and a later
    // photo's row has no height of its own to shift with. Every other view keeps
    // the shift by the growth, exactly as before.
    if (!wasAtBottom && preH > 0 && m_contentHeight > preH && m_scrollY > 0
        && !m_keepAnchorRebuild) {
        qreal pinned = 0;
        if (anchoredScrollY(anchor, /*albumOnly=*/true, &pinned))
            m_scrollY = pinned;
        else
            m_scrollY += (m_contentHeight - preH);
    }

    clampScroll();

    if (!qFuzzyCompare(oldH, m_contentHeight))
        emit contentHeightChanged();

    // Auto-scroll to bottom if we were at bottom, OR if the view is force-
    // pinned for the just-opened conversation (bug 1: keeps the newest
    // messages visible across the open-time cache-load/refreshLatest reset
    // storm, independent of the transient m_scrollY during those resets).
    if (wasAtBottom || m_forcePinBottom)
        scrollToBottom();
    // Content that fits the view has nowhere to scroll, so it is always "at the
    // bottom" without a scroll ever landing there.
    if (atBottom())
        syncSeenNewest();

    update();

    // The rows may have moved under a pointer that did not (a message arrived
    // while at the bottom, history was prepended): re-derive what is hovered.
    refreshHoverFromCursor();

    // Clean up selection — remove IDs that are no longer in the model
    if (m_selectionMode) {
        QSet<int> validIds;
        for (const auto &ml : m_layouts)
            validIds.insert(ml.messageId);
        m_selectedIds &= validIds;
        if (m_selectedIds.isEmpty())
            exitSelectionMode();
        else
            emit selectionChanged(m_selectedIds.size());
    }

    if (TalqLog::g_verbose) {
        TLOG(QString("[layout] %1 msgs in %2 ms (%3 cached, %4 fresh)")
                .arg(count).arg(timer.elapsed())
                .arg(cacheHits).arg(count - cacheHits));
    }
}

void ChatPainter::clampScroll()
{
    qreal maxScroll = qMax(0.0, m_contentHeight - height());
    m_scrollY = qBound(0.0, m_scrollY, maxScroll);
}

// ═══════════════════════════════════════════════════════
// Model signal handlers
// ═══════════════════════════════════════════════════════

void ChatPainter::onRowsInserted(const QModelIndex &, int, int)
{
    rebuildAllLayouts();
}

void ChatPainter::onRowsRemoved(const QModelIndex &, int, int)
{
    rebuildAllLayouts();
}

void ChatPainter::onDataChanged(const QModelIndex &topLeft, const QModelIndex &bottomRight,
                                const QList<int> &roles)
{
    // Read-receipts and send-status are paint-only — they don't affect any
    // rect or text in the layout. During polling these fire constantly; a
    // full rebuild here is what produced the multi-second freezes on long
    // chats. Skip the rebuild, refresh the stale fields on the cached
    // layouts in-place, then repaint.
    if (!roles.isEmpty()) {
        bool onlyPaintRoles = true;
        for (int role : roles) {
            if (role != MessageListModel::IsReadRole
             && role != MessageListModel::SendStatusRole) {
                onlyPaintRoles = false;
                break;
            }
        }
        if (onlyPaintRoles) {
            // Without this, the cached MessageLayout entries keep their
            // baked-in isRead/sendStatus from the original computeLayout
            // call, so the read-tick glyph wouldn't update until a full
            // rebuild (e.g. on chat switch).
            int first = topLeft.isValid() ? topLeft.row() : 0;
            int last  = bottomRight.isValid() ? bottomRight.row()
                                              : m_model->rowCount() - 1;
            QHash<int, QPair<bool, QString>> updates;
            for (int r = first; r <= last; ++r) {
                auto idx = m_model->index(r);
                int id = m_model->data(idx, MessageListModel::IdRole).toInt();
                // Skip only id 0 (rows that are not messages). A pending send has a
                // NEGATIVE temp id and used to be skipped here too -- yet it is the
                // one row whose status really changes what is drawn ("Sending..."
                // becomes the failed warning and back). Its layout sits in
                // m_layouts keyed by that id like any other, so the in-place patch
                // below reaches it; without this the bubble kept saying "Sending..."
                // until some unrelated rebuild (a banner appearing, a peer message).
                if (id == 0) continue;
                updates.insert(id, qMakePair(
                    m_model->data(idx, MessageListModel::IsReadRole).toBool(),
                    m_model->data(idx, MessageListModel::SendStatusRole).toString()));
            }
            for (auto &ml : m_layouts) {
                auto it = updates.constFind(ml.messageId);
                if (it != updates.constEnd()) {
                    ml.isRead = it->first;
                    ml.sendStatus = it->second;
                }
            }
            for (auto it = updates.constBegin(); it != updates.constEnd(); ++it) {
                auto cit = m_layoutCache.find(it.key());
                if (cit != m_layoutCache.end()) {
                    cit->second.isRead = it->first;
                    cit->second.sendStatus = it->second;
                }
            }
            update();
            return;
        }
    }
    rebuildAllLayouts();
}

void ChatPainter::onModelReset()
{
    clearLayoutCaches();
    rebuildAllLayouts();
}

// ═══════════════════════════════════════════════════════
// Geometry change
// ═══════════════════════════════════════════════════════

void ChatPainter::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    if (qAbs(qreal(width()) - m_lastWidth) > 0.5) {
        m_lastWidth = width();
        clearLayoutCaches();      // every layout is width-dependent
    }
    // Defer the rebuild — coalesces a window-drag's worth of resize ticks.
    m_resizeDebounceTimer->start();
    emit visibleHeightChanged();
}

bool ChatPainter::event(QEvent *e)
{
    if (e->type() == QEvent::ToolTip) {
        auto *he = static_cast<QHelpEvent*>(e);
        // Any tooltip raised below replaces whatever was up; only the reaction
        // branch sets this again.
        m_reactionTip = {};
        // The jump-to-bottom control first: it floats over the rows, and its
        // tooltip must not be shadowed by the timestamp tooltip of the row
        // behind it.
        const talq::JumpToBottomLayout jl = jumpToBottomLayout();
        if (talq::jumpToBottomHit(jl, he->pos().x(), he->pos().y())) {
            QToolTip::showText(he->globalPos(),
                jl.badgeText.empty()
                    ? tr("Jump to the latest message")
                    : tr("Jump to the latest message (%1 new)")
                          .arg(QString::fromStdString(jl.badgeText)),
                this);
            return true;
        }
        QPointF canvas(he->pos().x(), he->pos().y() + m_scrollY);
        // A code block's copy chip, before the timestamp tooltip: the chip sits
        // inside the body, never on the timestamp, but it is the more specific.
        {
            const int li = rowAt(canvas);
            CodeChip chip;
            if (li >= 0 && li < m_layouts.size()
                && codeChipAt(m_layouts[li], canvas, &chip)) {
                const bool copied =
                    (CodeChipKey{m_layouts[li].messageId, chip.blockIndex} == m_chipCopied);
                QToolTip::showText(he->globalPos(),
                                   copied ? tr("Copied") : tr("Copy code"), this);
                return true;
            }
        }
        // An unsent message: say what its clickable warning does, before the
        // timestamp tooltip that would otherwise sit on the same spot.
        {
            const int li = rowAt(canvas);
            if (li >= 0 && li < m_layouts.size() && isRetryTarget(m_layouts[li], canvas)) {
                QToolTip::showText(he->globalPos(),
                    tr("Not sent. Click to retry or discard."), this);
                return true;
            }
        }
        {
            const int li = rowAt(canvas);
            if (li >= 0 && li < m_layouts.size() && transcriptEligible(m_layouts[li])
                && m_layouts[li].transcriptBarRect.contains(canvas)) {
                const auto view = m_transcripts->lookup(talq::transcript::customId(
                    m_model->conversationToken(), m_layouts[li].messageId));
                const QString hit = hitTestAt(he->pos().x(), he->pos().y());
                // A failure shows its whole reason (the bar elides it to one line).
                // Server text, and a tooltip is rich text: escaped.
                const QString tip = view.state == VoiceTranscriptService::State::Failed
                        && !hit.endsWith(QLatin1String(":again"))
                    ? view.reason
                    : hit.endsWith(QLatin1String(":start")) ? tr("Transcribe this voice message on your server")
                    : hit.endsWith(QLatin1String(":cancel")) ? tr("Cancel transcription")
                    : hit.endsWith(QLatin1String(":hide")) ? tr("Hide transcript")
                    : hit.endsWith(QLatin1String(":show")) ? tr("Show transcript")
                    : hit.endsWith(QLatin1String(":again")) ? tr("Transcribe again")
                    : QString();
                if (tip.isEmpty())
                    QToolTip::hideText();
                else
                    QToolTip::showText(he->globalPos(), tip.toHtmlEscaped(), this);
                return true;
            }
        }
        // A voice card's waveform and speed chip.
        {
            const int li = rowAt(canvas);
            if (li >= 0 && li < m_layouts.size()) {
                const MessageLayout &ml = m_layouts[li];
                if (ml.hasFile && ml.albumIndex < 0 && !ml.fileRect.isNull()
                    && ml.fileMime.startsWith(QLatin1String("audio/"))
                    && ml.fileRect.contains(canvas)) {
                    const QString hit = hitTestAt(he->pos().x(), he->pos().y());
                    if (hit.startsWith(QLatin1String("voicespeed:"))) {
                        QToolTip::showText(he->globalPos(), tr("Playback speed"), this);
                        return true;
                    }
                    const QStringList parts = hit.mid(6).split(QLatin1Char(':'));
                    if (hit.startsWith(QLatin1String("audio:")) && parts.value(3) == QLatin1String("1")) {
                        QToolTip::showText(he->globalPos(), tr("Seek"), this);
                        return true;
                    }
                }
            }
        }
        // A reaction pill: who reacted. The pill is the more specific target, so it
        // goes before the timestamp below. An unsent or system row has no
        // reactions to ask about (messageId <= 0 / isSystem).
        {
            const int li = rowAt(canvas);
            ReactionPillHit hit;
            if (li >= 0 && li < m_layouts.size()
                && !m_layouts[li].isSystem && m_layouts[li].messageId > 0
                && reactionPillAt(m_layouts[li], canvas, &hit)) {
                showReactionTip(m_layouts[li], hit, he->globalPos());
                return true;
            }
        }
        for (const auto &ml : m_layouts) {
            if (ml.isSystem || ml.showDateSep) continue;
            if (!ml.timeRect.contains(canvas)) continue;
            QString full = QDateTime::fromSecsSinceEpoch(ml.timestamp)
                              .toString(QStringLiteral("dddd, d MMMM yyyy 'at' HH:mm:ss"));
            if (ml.lastEditTimestamp > 0) {
                QString edited = QDateTime::fromSecsSinceEpoch(ml.lastEditTimestamp)
                                   .toString(QStringLiteral("dddd, d MMMM yyyy 'at' HH:mm"));
                full += QStringLiteral("\nedited ") + edited;
            }
            // Which app sent it. Older TalQ versions did not say, so "another app" may be one of those.
            full += QStringLiteral("\n") + (ml.sentWith.isEmpty()
                ? tr("Sent with another app or an older TalQ")
                : tr("Sent with %1").arg(ml.sentWith));
            QToolTip::showText(he->globalPos(), full, this);
            return true;
        }
        QToolTip::hideText();
        return true;
    }
    // Intercept Ctrl+C when we have a text selection — claim the shortcut
    // so it doesn't go to the composer or other widgets
    if (e->type() == QEvent::ShortcutOverride) {
        auto *ke = static_cast<QKeyEvent *>(e);
        if (ke->matches(QKeySequence::Copy) && m_textSelection.hasSelection()) {
            e->accept();
            return true;
        }
    }
    if (e->type() == QEvent::HoverMove) {
        if (!m_selectionMode) {
            auto *he = static_cast<QHoverEvent *>(e);
            setHoveredPos(he->position().x(), he->position().y());
        }
        return true;
    }
    if (e->type() == QEvent::HoverLeave) {
        clearHover();
        return true;
    }
    return QWidget::event(e);
}

// ═══════════════════════════════════════════════════════
// Input handling
// ═══════════════════════════════════════════════════════

void ChatPainter::wheelEvent(QWheelEvent *event)
{
    // Sideways -- a horizontal wheel, a tilt, or Shift + the wheel -- over a code
    // block that scrolls: move that block, and nothing else. At either end of the
    // line the event is still taken, so Shift + wheel never scrolls the chat
    // under a pointer that is on a wide block. Anywhere else everything is as it
    // was: only the vertical delta scrolls the chat.
    const qreal sideways = talq::codeScrollWheelStep(
        event->angleDelta().x(), event->angleDelta().y(),
        event->modifiers().testFlag(Qt::ShiftModifier));
    if (sideways != 0.0) {
        const QPointF canvasPos(event->position().x(), event->position().y() + m_scrollY);
        const int idx = rowAt(canvasPos);
        CodeScroll s;
        if (idx >= 0 && idx < m_layouts.size() && codeScrollAt(m_layouts[idx], canvasPos, &s)) {
            setCodeScroll(m_layouts[idx].messageId, s, s.offset + sideways);
            event->accept();
            return;
        }
    }

    qreal delta = event->angleDelta().y();
    // Standard scroll: 120 units = ~3 lines, we use ~40px per 120 units
    qreal scroll = -delta / 120.0 * 40.0;
    // setScrollY re-derives hover and the cursor itself (refreshHoverFromCursor):
    // the rows move under a stationary pointer on EVERY scroll route, not only
    // the wheel, so it is done where the scroll position changes.
    setScrollY(m_scrollY + scroll);
    event->accept();
}

void ChatPainter::mousePressEvent(QMouseEvent *event)
{
    // The jump-to-bottom control floats over the rows, so it is claimed BEFORE
    // any row gesture. Otherwise a press on it would anchor a text selection in
    // the message behind it, a slight drag would enter whole-message selection
    // mode, and a right-click would open that message's context menu. Both
    // buttons are swallowed; only a left click on release acts (see
    // mouseReleaseEvent).
    //
    // Qt has already moved keyboard focus here by now (ClickFocus). The control
    // is a button, not content, so it hands focus straight back: someone who
    // was typing a draft keeps typing into it after the jump.
    // Every button is claimed on the control, not just left and right: Qt gives
    // click focus for a middle or side-button press too.
    m_focusGuard.beginPress();
    // A press whose release never reached us (window deactivated mid-click)
    // must not leave a stale claim that swallows the NEXT release. The jump
    // control's flag has the same lifetime and needs the same reset: left set,
    // the next ordinary click took the jump branch of mouseReleaseEvent, which
    // returned before m_dragging was cleared and lost that click's action.
    m_chipPressed = {};
    m_jumpPressed = false;
    m_codeBarDrag = {};
    m_voiceDrag = {};
    const QString claimHit = hitTestAt(event->position().x(), event->position().y());
    if (claimHit == QLatin1String("jumpbottom")) {
        m_jumpPressed = (event->button() == Qt::LeftButton);
        m_focusGuard.giveBack();
        event->accept();
        return;
    }

    // A code block's copy chip is claimed the same way and for the same reasons:
    // it is a button drawn over content. Falling through would anchor a text
    // selection in the code under it, and a slight drag while clicking would
    // enter whole-message selection mode (m_dragging below). It hands focus
    // straight back so the composer keeps the caret and the copied code can be
    // pasted at once. Left button only; a right-click on a chip is still the
    // message's context menu.
    {
        int chipMsg = 0, chipBlock = -1;
        if (parseCodeCopyToken(claimHit, &chipMsg, &chipBlock)
            && event->button() != Qt::RightButton) {
            // Left arms the copy. A middle / side button does nothing here, but
            // Qt has already moved click focus to the chat, so it is handed back
            // like the jump control's every button (a press on a button is not
            // content). Right is left alone: it is still the context menu.
            if (event->button() == Qt::LeftButton)
                m_chipPressed = CodeChipKey{chipMsg, chipBlock};
            m_focusGuard.giveBack();
            event->accept();
            return;
        }
    }

    // A wide code block's scrollbar: claimed the same way, for the same reasons
    // (a press there would anchor a text selection or start a whole-message
    // drag). Left grabs it; a middle / side button only hands focus back; right
    // is still the message's context menu.
    {
        int barMsg = 0, barBlock = -1;
        if (parseCodeScrollToken(claimHit, &barMsg, &barBlock)
            && event->button() != Qt::RightButton) {
            if (event->button() == Qt::LeftButton)
                beginCodeBarDrag(barMsg, barBlock, event->position().x());
            m_focusGuard.giveBack();
            event->accept();
            return;
        }
    }

    // A voice card's waveform: claimed like the code scrollbar, so dragging
    // along the bars seeks instead of selecting text or messages. Left button,
    // outside selection mode (there a click selects the row); a right-click is
    // still the message's menu.
    if (claimHit.startsWith(QLatin1String("audio:")) && event->button() == Qt::LeftButton
        && !m_selectionMode && !(event->modifiers() & Qt::ControlModifier)) {
        const QStringList parts = claimHit.mid(6).split(QLatin1Char(':'));
        if (parts.size() >= 5 && parts[3] == QLatin1String("1")) {
            m_voiceDrag.messageId = parts[0].toInt();
            m_voiceDrag.fileId = parts[1].toInt();
            m_voiceDrag.fileName = parts.mid(4).join(QLatin1Char(':'));
            m_voiceDrag.fraction = parts[2].toInt() / 1000.0;
            if (m_voiceDrag.valid()) {
                if (m_textSelection.hasSelection())
                    m_textSelection.clear();
                m_focusGuard.giveBack();
                update();
                event->accept();
                return;
            }
            m_voiceDrag = {};
        }
    }

    if (event->button() == Qt::LeftButton || event->button() == Qt::RightButton) {
        m_dragging = true;
        m_dragMoved = false;
        m_draggingScrollbar = false;
        m_pressCanvasPos = event->position();
        m_dragStartY = event->position().y();
        m_dragStartScroll = m_scrollY;
        m_pressHit = hitTestAt(event->position().x(), event->position().y());

        // Scrollbar grab: left-button press in the rightmost ~14 px column,
        // when content overflows. This pre-empts drag-to-select / text-anchor.
        if (event->button() == Qt::LeftButton
            && m_contentHeight > height()
            && event->position().x() >= width() - talq::kScrollbarGrabStrip) {
            qreal viewH = height();
            qreal thumbH = qMax(20.0, (viewH / m_contentHeight) * viewH);
            qreal maxScroll = m_contentHeight - viewH;
            qreal thumbY = (m_scrollY / maxScroll) * (viewH - thumbH);
            qreal cy = event->position().y();
            // If press lands on the thumb, keep the relative offset so dragging
            // feels natural. If it lands on empty track, jump the thumb center
            // to the cursor.
            if (cy >= thumbY && cy <= thumbY + thumbH) {
                m_scrollbarThumbOffset = cy - thumbY;
            } else {
                m_scrollbarThumbOffset = thumbH / 2.0;
                // Immediate jump for track clicks.
                qreal newThumbY = qBound(0.0, cy - thumbH / 2.0, viewH - thumbH);
                setScrollY((newThumbY / (viewH - thumbH)) * maxScroll);
            }
            m_draggingScrollbar = true;
            m_focusGuard.giveBack();   // a scrollbar is not content: no focus, like QScrollBar
            event->accept();
            return;
        }

        // Check if press lands on body text (for text selection)
        m_textAnchorSet = false;
        m_wordSelectMode = false;
        if (event->button() == Qt::LeftButton && !m_selectionMode
            && !(event->modifiers() & Qt::ControlModifier)) {
            QPointF canvasPos(event->position().x(), event->position().y() + m_scrollY);
            int idx = rowAt(canvasPos);
            if (isOnBodyText(canvasPos, idx)) {
                // Don't start text selection if clicking a link (or a task box,
                // which is a control like a link)
                const auto &ml = m_layouts[idx];
                QString link = hitTestLink(ml, canvasPos);
                if (link.isEmpty() && !m_pressHit.startsWith(QLatin1String("task:"))) {
                    int cursorPos = hitTestBodyCursor(ml, canvasPos);
                    if (cursorPos >= 0) {
                        m_textAnchorSet = true;
                        m_textSelection.anchorLayoutIdx = idx;
                        m_textSelection.anchorCursorPos = cursorPos;
                        m_textSelection.activeLayoutIdx = idx;
                        m_textSelection.activeCursorPos = cursorPos;
                        m_textSelection.active = false;  // not yet — wait for drag
                    }
                }
            }
        }

        // Left click clears any existing text selection (unless we just set a new anchor)
        // Right click preserves selection (for future context menu)
        if (event->button() == Qt::LeftButton && !m_textAnchorSet && m_textSelection.hasSelection()) {
            m_textSelection.clear();
            update();
        }

        event->accept();
    }
}

void ChatPainter::mouseMoveEvent(QMouseEvent *event)
{
    // Scrollbar drag: translate cursor Y into a new scroll position.
    if (m_draggingScrollbar && (event->buttons() & Qt::LeftButton)) {
        qreal viewH = height();
        qreal thumbH = qMax(20.0, (viewH / m_contentHeight) * viewH);
        qreal maxScroll = m_contentHeight - viewH;
        qreal newThumbY = qBound(0.0,
            event->position().y() - m_scrollbarThumbOffset,
            viewH - thumbH);
        setScrollY((newThumbY / (viewH - thumbH)) * maxScroll);
        event->accept();
        return;
    }

    // A code block's scrollbar held by the left button: the thumb follows the
    // pointer. A release that never reached us (the button let go outside the
    // window) ends the drag at the first move without the button.
    // A held waveform: the shown position follows the pointer along the card
    // that was pressed (found again by its message: a re-layout may have moved
    // it). A release that never reached us ends it at the first move without
    // the button.
    if (m_voiceDrag.valid()) {
        if (event->buttons() & Qt::LeftButton) {
            for (const MessageLayout &ml : std::as_const(m_layouts)) {
                if (ml.messageId != m_voiceDrag.messageId || ml.fileId != m_voiceDrag.fileId)
                    continue;
                m_voiceDrag.fraction = waveFraction(voiceCardRects(ml.fileRect), event->position().x());
                break;
            }
            update();
            event->accept();
            return;
        }
        m_voiceDrag = {};
        update();
    }

    if (m_codeBarDrag.valid()) {
        if (event->buttons() & Qt::LeftButton) {
            CodeScroll s;
            if (findCodeScroll(m_codeBarDrag.messageId, m_codeBarDrag.blockIndex, &s))
                setCodeScroll(m_codeBarDrag.messageId, s,
                              talq::codeScrollOffsetForThumb(
                                  s.bar, event->position().x() - m_codeBarGrab, s.maxOffset));
            event->accept();
            return;
        }
        m_codeBarDrag = {};
        update();
    }

    if (m_dragging) {
        qreal dx = event->position().x() - m_pressCanvasPos.x();
        qreal dy = event->position().y() - m_dragStartY;
        if (!m_dragMoved && (qAbs(dx) > 4 || qAbs(dy) > 4))
            m_dragMoved = true;

        if (m_dragMoved && event->buttons() & Qt::LeftButton) {
            // Text selection: drag started on body text
            if (m_textAnchorSet) {
                m_textSelection.active = true;
                setFocus(Qt::MouseFocusReason);
                QPointF canvasPos(event->position().x(), event->position().y() + m_scrollY);
                int idx = rowAt(canvasPos);

                // Clamp to valid range
                if (idx < 0) idx = 0;
                if (idx >= m_layouts.size()) idx = m_layouts.size() - 1;

                if (idx >= 0 && idx < m_layouts.size()) {
                    const auto &ml = m_layouts[idx];
                    if (ml.bodyDoc && !ml.isSystem) {
                        int cursorPos = hitTestBodyCursor(ml, canvasPos);
                        if (cursorPos < 0) {
                            // Mouse is outside body rect — clamp to start or end
                            if (canvasPos.y() < ml.bodyRect.top())
                                cursorPos = 0;
                            else
                                cursorPos = ml.bodyDoc->characterCount() - 1;
                        }

                        // Word-select mode: snap to word boundaries
                        if (m_wordSelectMode && ml.bodyDoc) {
                            QTextCursor wc(ml.bodyDoc.get());
                            wc.setPosition(cursorPos);
                            wc.select(QTextCursor::WordUnderCursor);

                            int anchorIdx = m_textSelection.anchorLayoutIdx;
                            // Determine direction: is active before or after anchor?
                            bool before = (idx < anchorIdx)
                                || (idx == anchorIdx && cursorPos < m_wordAnchorStart);
                            if (before) {
                                // Dragging backward: anchor at word end, active at word start
                                m_textSelection.anchorCursorPos = m_wordAnchorEnd;
                                cursorPos = wc.selectionStart();
                            } else {
                                // Dragging forward: anchor at word start, active at word end
                                m_textSelection.anchorCursorPos = m_wordAnchorStart;
                                cursorPos = wc.selectionEnd();
                            }
                        }

                        m_textSelection.activeLayoutIdx = idx;
                        m_textSelection.activeCursorPos = cursorPos;
                    } else {
                        // System message or no body — clamp to nearest boundary
                        if (idx < m_textSelection.anchorLayoutIdx) {
                            // Dragging upward past a system msg — use the message above it
                            for (int j = idx; j >= 0; --j) {
                                if (!m_layouts[j].isSystem && m_layouts[j].bodyDoc) {
                                    m_textSelection.activeLayoutIdx = j;
                                    m_textSelection.activeCursorPos = 0;
                                    break;
                                }
                            }
                        } else {
                            // Dragging downward past a system msg
                            for (int j = idx; j < m_layouts.size(); ++j) {
                                if (!m_layouts[j].isSystem && m_layouts[j].bodyDoc) {
                                    m_textSelection.activeLayoutIdx = j;
                                    m_textSelection.activeCursorPos = m_layouts[j].bodyDoc->characterCount() - 1;
                                    break;
                                }
                            }
                        }
                    }
                }

                setCursor(Qt::IBeamCursor);
                update();
                event->accept();
                return;
            }

            // Whole-message selection: drag NOT on body text (text selection returned above),
            // or already in selection mode. Dragging across messages enters selection mode
            // even without Ctrl — Ctrl is optional.
            {
                if (!m_selectionMode) {
                    qreal pressCanvasY = m_pressCanvasPos.y() + m_scrollY;
                    int pressIdx = rowAt(QPointF(m_pressCanvasPos.x(), pressCanvasY));
                    if (pressIdx >= 0 && pressIdx < m_layouts.size()) {
                        const auto &ml = m_layouts[pressIdx];
                        if (!ml.isSystem && ml.messageId > 0)
                            enterSelectionMode(ml.messageId);
                    }
                }

                if (m_selectionMode) {
                    qreal canvasY = event->position().y() + m_scrollY;
                    int idx = rowAt(QPointF(event->position().x(), canvasY));
                    if (idx >= 0 && idx < m_layouts.size()) {
                        const auto &ml = m_layouts[idx];
                        if (!ml.isSystem && ml.messageId > 0
                            && !m_selectedIds.contains(ml.messageId)) {
                            m_selectedIds.insert(ml.messageId);
                            emit selectionChanged(m_selectedIds.size());
                            update();
                        }
                    }
                }
            }
        }

        event->accept();
        return;
    }

    // Not dragging — update hover state and cursor
    updateHoverAt(event->position());
}

void ChatPainter::mouseReleaseEvent(QMouseEvent *event)
{
    // Pair of the jump-to-bottom claim in mousePressEvent. Fires only when the
    // release is still on the control, so pressing and dragging off cancels, as
    // with any button. scrollToBottom, not pinToBottom: the pin exists for the
    // open-time reset storm, and live messages after landing are already
    // followed by the at-bottom check in MainWindow.
    if (m_jumpPressed) {
        m_jumpPressed = false;
        m_dragging = false;   // never leave a drag armed behind an early return
        if (event->button() == Qt::LeftButton
            && talq::jumpToBottomHit(jumpToBottomLayout(),
                                     event->position().x(), event->position().y())) {
            // Remembered for mouseDoubleClickEvent: this click hides the control.
            m_jumpClickMs  = QDateTime::currentMSecsSinceEpoch();
            m_jumpClickPos = event->position();
            scrollToBottom();
        }
        event->accept();
        return;
    }

    // Pair of the waveform claim in mousePressEvent: a click or a drag along the
    // bars seeks to where it was let go.
    if (m_voiceDrag.valid()) {
        const VoiceDrag drag = m_voiceDrag;
        m_voiceDrag = {};
        m_dragging = false;
        if (event->button() == Qt::LeftButton)
            voiceCardAction(drag.messageId, drag.fileId, drag.fileName, drag.fraction, true);
        update();
        refreshHoverFromCursor();
        event->accept();
        return;
    }

    // Pair of the code scrollbar claim in mousePressEvent: the drag ends where it
    // is; there is nothing to fire.
    if (m_codeBarDrag.valid()) {
        m_codeBarDrag = {};
        m_dragging = false;
        update();
        refreshHoverFromCursor();
        event->accept();
        return;
    }

    // Pair of the code-chip claim in mousePressEvent. Fires only when the
    // release is still on the SAME chip, so pressing and dragging off cancels,
    // as with any button. Re-resolved from the message id and block ordinal at
    // release time: a scroll, or a layout rebuild, between press and release
    // must not copy a different block.
    if (m_chipPressed.valid()) {
        const CodeChipKey pressed = m_chipPressed;
        m_chipPressed = {};
        m_dragging = false;
        if (event->button() == Qt::LeftButton) {
            int msgId = 0, blockIdx = -1;
            if (parseCodeCopyToken(hitTestAt(event->position().x(), event->position().y()),
                                   &msgId, &blockIdx)
                && CodeChipKey{msgId, blockIdx} == pressed)
                copyCodeBlock(pressed.messageId, pressed.blockIndex);
        }
        event->accept();
        return;
    }

    if (!m_dragging) return;
    m_dragging = false;

    // End-of-scrollbar-drag: swallow and return without touching selection state.
    if (m_draggingScrollbar) {
        m_draggingScrollbar = false;
        event->accept();
        return;
    }

    // Text selection: if selection is active (from drag or double-click), freeze and done
    if (m_textAnchorSet && m_textSelection.active) {
        m_textAnchorSet = false;
        event->accept();
        return;
    }
    m_textAnchorSet = false;

    // If we had a text selection and user left-clicked (no drag), clear it
    // Right-click preserves selection (for context menu / copy)
    if (!m_dragMoved && event->button() == Qt::LeftButton && m_textSelection.hasSelection()) {
        m_textSelection.clear();
        update();
    }

    if (!m_dragMoved && event->button() == Qt::LeftButton) {
        // Selection mode: click toggles selection on entire row
        if (m_selectionMode) {
            qreal canvasY = event->position().y() + m_scrollY;
            int idx = rowAt(QPointF(event->position().x(), canvasY));
            if (idx >= 0 && idx < m_layouts.size()) {
                const auto &ml = m_layouts[idx];
                if (!ml.isSystem && ml.messageId > 0)
                    toggleMessageSelection(ml.messageId);
            }
        }
        // Ctrl+Click: enter selection mode with this message
        else if (event->modifiers() & Qt::ControlModifier) {
            qreal canvasY = event->position().y() + m_scrollY;
            int idx = rowAt(QPointF(event->position().x(), canvasY));
            if (idx >= 0 && idx < m_layouts.size()) {
                const auto &ml = m_layouts[idx];
                if (!ml.isSystem && ml.messageId > 0)
                    enterSelectionMode(ml.messageId);
            }
        }
        // Normal click: existing hit-test logic
        else {
            QString hit = m_pressHit;
            if (hit.startsWith("link:")) {
                QString url = hit.mid(5);
                // The one list of what a link may open: http, https, mailto, tel
                // (core/MarkdownHtml.h) -- the same one the renderer uses to
                // decide what becomes a link at all. A link card is http(s) only.
                if (talq::markdown::isOpenableLinkUrl(url))
                    emit linkActivated(url);
            } else if (hit.startsWith(QLatin1String("task:"))) {
                // Only when the release is still on the same box of the same
                // message in the same state: a scroll, a re-layout or the
                // server's echo between press and release cancels the tick.
                const QStringList tparts = hit.mid(5).split(QLatin1Char(':'));
                bool okId = false, okBox = false;
                const int tMsgId = tparts.size() == 3 ? tparts[0].toInt(&okId) : 0;
                const int tBox = tparts.size() == 3 ? tparts[1].toInt(&okBox) : -1;
                if (okId && okBox && tMsgId > 0 && tBox >= 0
                    && hitTestAt(event->position().x(), event->position().y()) == hit)
                    emit taskBoxToggled(tMsgId, tBox, tparts[2] == QLatin1String("1"));
            } else if (hit.startsWith("reaction:")) {
                QStringList rparts = hit.mid(9).split(":");
                if (rparts.size() >= 2)
                    emit reactionClicked(rparts[0].toInt(), rparts.mid(1).join(":"));
            } else if (hit.startsWith("jumpto:")) {
                const int parentId = hit.mid(7).toInt();
                if (parentId > 0) emit quotedMessageClicked(parentId);
            } else if (hit.startsWith("poll:")) {
                const int pid = hit.mid(5).toInt();
                if (pid > 0) emit pollClicked(pid);
            } else if (hit.startsWith(QLatin1String("transcribe:"))) {
                const QStringList parts = hit.mid(11).split(QLatin1Char(':'));
                const int id = parts.value(0).toInt();
                const int idx = rowAt(QPointF(event->position().x(), event->position().y() + m_scrollY));
                if (parts.size() == 2 && idx >= 0 && idx < m_layouts.size()
                    && m_layouts[idx].messageId == id
                    && hitTestAt(event->position().x(), event->position().y()) == hit) {
                    const QString key = talq::transcript::customId(m_model->conversationToken(), id);
                    if (parts[1] == QLatin1String("cancel")) m_transcripts->cancel(key);
                    else if (parts[1] == QLatin1String("hide")) m_transcripts->setCollapsed(key, true);
                    else if (parts[1] == QLatin1String("show")) m_transcripts->setCollapsed(key, false);
                    else if (parts[1] == QLatin1String("again")
                             && !m_transcripts->availableLanguages().isEmpty())
                        // The language is chosen first (MainWindow's menu): a wrong
                        // language is the usual reason to transcribe again.
                        emit transcribeAgainRequested(id, m_layouts[idx].fileId,
                                                      mapToGlobal(event->position().toPoint()));
                    // A Retry after a failed "Transcribe again" schedules again: a lookup
                    // would only find the old transcript.
                    else m_transcripts->start(m_model->conversationToken(), id, m_layouts[idx].fileId,
                        parts[1] == QLatin1String("again") ||
                        (parts[1] == QLatin1String("retry") &&
                         m_transcripts->lookup(key).hasResult));
                }
            } else if (hit.startsWith("audio:")) {
                // A waveform press never gets here (claimed above): this is the
                // ring or the rest of the card, a play or a pause.
                QStringList parts = hit.mid(6).split(":");
                if (parts.size() >= 5) {
                    const int msgId = parts[0].toInt();
                    const int fid = parts[1].toInt();
                    const double frac = parts[2].toInt() / 1000.0;
                    const bool onTrack = parts[3] == QLatin1String("1");
                    const QString fname = parts.mid(4).join(":");
                    if (fid > 0) voiceCardAction(msgId, fid, fname, frac, onTrack);
                }
            } else if (hit.startsWith(QLatin1String("voicespeed:"))) {
                // Only when the release is still on the chip.
                if (hitTestAt(event->position().x(), event->position().y()) == hit)
                    emit audioSpeedClicked();
            } else if (hit.startsWith("file:")) {
                QStringList parts = hit.mid(5).split(":");
                if (parts.size() >= 4) {
                    const int msgId = parts[0].toInt();
                    int fid = parts[1].toInt();
                    QString mime = parts[2];
                    QString fname = parts.mid(3).join(":");
                    emit fileClicked(fid, mime, fname, msgId);
                }
            } else if (hit.startsWith(QLatin1String("sticker:"))) {
                if (hitTestAt(event->position().x(), event->position().y()) == hit)
                    emit stickerClicked(hit.mid(8));
            } else if (hit.startsWith("reply:")) {
                qreal canvasY = event->position().y() + m_scrollY;
                int clickIdx = rowAt(QPointF(event->position().x(), canvasY));
                if (clickIdx >= 0 && clickIdx < m_layouts.size()) {
                    const auto &clickMl = m_layouts[clickIdx];
                    emit replyRequested(clickMl.messageId, clickMl.actorName, clickMl.bodyHtml);
                }
            } else if (hit.startsWith("avatar:")) {
                const int aMsgId = hit.mid(7).toInt();
                const int aIdx = rowAt(QPointF(event->position().x(), event->position().y() + m_scrollY));
                if (aIdx >= 0 && aIdx < m_layouts.size()) {
                    const auto &aMl = m_layouts[aIdx];
                    // The row under the cursor must still be the row that was
                    // pressed; a scroll between press and release would
                    // otherwise open a card for the wrong person.
                    if (aMl.messageId == aMsgId && !aMl.actorId.isEmpty()) {
                        const QRectF r = aMl.avatarRect;
                        const QRect anchor(
                            mapToGlobal(QPoint(qRound(r.left()),
                                               qRound(r.top() - m_scrollY))),
                            QSize(qRound(r.width()), qRound(r.height())));
                        emit avatarClicked(aMl.actorId, aMl.actorName, anchor);
                    }
                }
            } else if (hit.startsWith("retry:")) {
                const int tempId = hit.mid(6).toInt();
                const int tIdx = rowAt(QPointF(event->position().x(), event->position().y() + m_scrollY));
                // The row under the cursor must still be the row that was pressed
                // (a scroll, or a delivery swapping the temp for the real message,
                // between press and release).
                if (tempId < 0 && tIdx >= 0 && tIdx < m_layouts.size()
                    && m_layouts[tIdx].messageId == tempId) {
                    emit retryRequested(tempId, mapToGlobal(event->position().toPoint()));
                }
            } else if (hit.startsWith("react:")) {
                int rMsgId = hit.mid(6).toInt();
                int rIdx = rowAt(QPointF(event->position().x(), event->position().y() + m_scrollY));
                if (rIdx >= 0 && rIdx < m_layouts.size()) {
                    QRectF reactR = hoverBarReactRect(m_layouts[rIdx]);
                    QPoint btnCenter = mapToGlobal(QPoint(
                        qRound(reactR.center().x()),
                        qRound(reactR.center().y() - m_scrollY)));
                    emit reactRequested(rMsgId, btnCenter);
                }
            }
        }
    }

    // Right-click → copy menu for selected text, or normal context menu
    if (!m_dragMoved && event->button() == Qt::RightButton) {
        if (m_selectionMode) {
            emit selectionContextMenuRequested(mapToGlobal(event->position().toPoint()));
        } else if (m_textSelection.hasSelection()) {
            QMenu menu(this);
            QAction *copyAction = menu.addAction(tr("Copy"));
            if (menu.exec(mapToGlobal(event->position().toPoint())) == copyAction) {
                copySelectedText();
            }
            m_textSelection.clear();
            update();
        } else {
            QVariantMap msg = messageAt(event->position().x(), event->position().y());
            if (msg.value("messageId").toInt() > 0) {
                emit contextMenuRequested(msg, mapToGlobal(event->position().toPoint()));
            }
        }
    }
    event->accept();
}

void ChatPainter::mouseDoubleClickEvent(QMouseEvent *event)
{
    // A fast double-click on the jump control: its first click already took the
    // view to the bottom and hid the control, so the second press arrives here
    // as a double-click over whatever message is now under the cursor. Swallow
    // it, or it would select a word in that message.
    //
    // Qt gives click focus on a double-click too, so each path below consumes
    // this event's focus record exactly once: here, in mousePressEvent (which
    // QWidget::mouseDoubleClickEvent forwards to), or before the word-select.
    if (QDateTime::currentMSecsSinceEpoch() - m_jumpClickMs
            <= QApplication::doubleClickInterval()
        && (event->position() - m_jumpClickPos).manhattanLength()
            <= 2 * QApplication::startDragDistance()) {
        m_focusGuard.beginPress();
        m_focusGuard.giveBack();
        event->accept();
        return;
    }
    // A double-click on the control while it is still visible (its first click
    // did not fire the jump: a right-click, or a press dragged off). Qt sends
    // no press for the second click, only this event, so claim it exactly as
    // mousePressEvent would -- the release that follows fires the jump -- or it
    // would fall through to selecting a word under the control.
    const QString dblHit = hitTestAt(event->position().x(), event->position().y());
    if (dblHit == QLatin1String("jumpbottom")) {
        m_focusGuard.beginPress();
        m_jumpPressed = (event->button() == Qt::LeftButton);
        m_focusGuard.giveBack();
        event->accept();
        return;
    }
    // Same for a code chip: a fast second click arrives here, not as a press,
    // and would otherwise word-select the code under the chip and take focus.
    // The release that follows copies (idempotently), as for the jump control.
    {
        int chipMsg = 0, chipBlock = -1;
        if (event->button() == Qt::LeftButton
            && parseCodeCopyToken(dblHit, &chipMsg, &chipBlock)) {
            // Left only: a right DOUBLE-click on a chip falls through to
            // QWidget::mouseDoubleClickEvent like anywhere else on the message,
            // so its second click still opens the context menu.
            m_focusGuard.beginPress();
            m_chipPressed = CodeChipKey{chipMsg, chipBlock};
            m_focusGuard.giveBack();
            event->accept();
            return;
        }
    }
    // And for a code block's scrollbar: the second click of a fast double-click
    // arrives here, and would otherwise select the word nearest the bar.
    {
        int barMsg = 0, barBlock = -1;
        if (event->button() == Qt::LeftButton
            && parseCodeScrollToken(dblHit, &barMsg, &barBlock)) {
            m_focusGuard.beginPress();
            beginCodeBarDrag(barMsg, barBlock, event->position().x());
            m_focusGuard.giveBack();
            event->accept();
            return;
        }
    }

    if (event->button() != Qt::LeftButton || m_selectionMode) {
        QWidget::mouseDoubleClickEvent(event);
        return;
    }

    m_focusGuard.beginPress();
    // A double-click on the scrollbar strip: no word to select there, and the
    // scrollbar does not take focus (see the grab in mousePressEvent).
    if (m_contentHeight > height()
        && event->position().x() >= width() - talq::kScrollbarGrabStrip) {
        m_focusGuard.giveBack();
        event->accept();
        return;
    }

    QPointF canvasPos(event->position().x(), event->position().y() + m_scrollY);
    int idx = rowAt(canvasPos);
    if (idx < 0 || idx >= m_layouts.size()) return;

    const auto &ml = m_layouts[idx];
    if (ml.isSystem || !ml.bodyDoc) return;

    int cursorPos = hitTestBodyCursor(ml, canvasPos);
    if (cursorPos < 0) return;

    QTextCursor cursor(ml.bodyDoc.get());
    cursor.setPosition(cursorPos);
    cursor.select(QTextCursor::WordUnderCursor);

    m_textSelection.anchorLayoutIdx = idx;
    m_textSelection.anchorCursorPos = cursor.selectionStart();
    m_textSelection.activeLayoutIdx = idx;
    m_textSelection.activeCursorPos = cursor.selectionEnd();
    m_textSelection.active = true;
    setFocus(Qt::MouseFocusReason);

    // Save word boundaries for word-by-word extension
    m_wordSelectMode = true;
    m_wordAnchorStart = cursor.selectionStart();
    m_wordAnchorEnd = cursor.selectionEnd();

    // Set up drag state so the user can extend selection by continuing to drag
    m_dragging = true;
    m_dragMoved = false;
    m_textAnchorSet = true;
    m_pressCanvasPos = event->position();
    m_dragStartY = event->position().y();
    m_dragStartScroll = m_scrollY;

    update();
    event->accept();
}

void ChatPainter::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void ChatPainter::dropEvent(QDropEvent *event)
{
    QStringList files;
    for (const QUrl &url : event->mimeData()->urls())
        if (url.isLocalFile())
            files.append(url.toLocalFile());
    if (!files.isEmpty())
        emit filesDropped(files);
    event->acceptProposedAction();
}

void ChatPainter::keyPressEvent(QKeyEvent *event)
{
    if (m_selectionMode && event->key() == Qt::Key_Escape) {
        exitSelectionMode();
        event->accept();
        return;
    }
    // Ctrl+C: copy selected text
    if (event->matches(QKeySequence::Copy) && m_textSelection.hasSelection()) {
        copySelectedText();
        event->accept();
        return;
    }
    // Escape clears text selection
    if (event->key() == Qt::Key_Escape && m_textSelection.hasSelection()) {
        m_textSelection.clear();
        update();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

QString ChatPainter::hitTestLink(const MessageLayout &ml, const QPointF &canvasPos) const
{
    if (!ml.bodyDoc || ml.bodyRect.isNull()) return {};

    // bodyRect is canvas-absolute, canvasPos is canvas-absolute
    QPointF bodyLocal(canvasPos.x() - ml.bodyRect.x(), canvasPos.y() - ml.bodyRect.y());
    if (bodyLocal.x() < 0 || bodyLocal.y() < 0
        || bodyLocal.x() > ml.bodyRect.width() || bodyLocal.y() > ml.bodyRect.height())
        return {};

    // In the document's own coordinates: a code block scrolled sideways shows
    // its text `offset` along, and a link hidden beside its panel is no hit.
    QPointF docPos;
    if (!bodyDocPoint(ml, canvasPos, false, &docPos))
        return {};
    return ml.bodyDoc->documentLayout()->anchorAt(docPos);
}

// Reaction pill geometry inputs — single source for BOTH paintReactions and
// hitTestReaction. Sharing layoutReactionPills() alone was not enough: the
// two call sites still each named padX/emojiCountGap/pillGap and rebuilt the
// two QFonts as separate literals, so the geometry could still fork if one
// site's numbers were edited without the other's. These two helpers are the
// only place those numbers and font specs are allowed to exist.
talq::ReactionLayoutParams ChatPainter::reactionLayoutParams(const QRectF &barRect) const
{
    talq::ReactionLayoutParams lp;
    lp.barLeft  = barRect.left();
    lp.barRight = barRect.right();
    lp.padX = 6;
    lp.emojiCountGap = 3;
    lp.pillGap = 4;
    return lp;
}

ChatPainter::ReactionFonts ChatPainter::reactionFonts() const
{
    ReactionFonts f;
    f.emoji = m_theme.bodyFont();
    f.emoji.setPixelSize(13);
    f.count = m_theme.timeFont();
    f.count.setPixelSize(11);
    return f;
}

// The ONE walk of the pill geometry for everything that asks "which pill is under
// this point": a click (hitTestReaction), the hover prefetch and the tooltip.
bool ChatPainter::reactionPillAt(const MessageLayout &ml, const QPointF &canvasPos,
                                 ReactionPillHit *out) const
{
    if (!ml.reactBarRect.contains(canvasPos)) return false;

    QStringList tokens = ml.reactions.split(QStringLiteral("  "), Qt::SkipEmptyParts);

    // Must match paintReactions exactly — same fonts, same padding, same
    // overflow rule. That is why both the arithmetic (ReactionLayout.h) and
    // its inputs (reactionLayoutParams/reactionFonts, above) are shared.
    const ReactionFonts fonts = reactionFonts();
    QFontMetrics fmEmoji(fonts.emoji);
    QFontMetrics fmCount(fonts.count);

    QStringList emojis, counts;
    std::vector<talq::ReactionMetrics> metrics;
    for (const QString &token : tokens) {
        int lastSpace = token.lastIndexOf(' ');
        if (lastSpace <= 0) continue;
        const QString emoji = token.left(lastSpace);
        const QString count = token.mid(lastSpace + 1);
        emojis << emoji;
        counts << count;
        metrics.push_back({ fmEmoji.horizontalAdvance(emoji),
                            fmCount.horizontalAdvance(count) });
    }

    const auto rects = talq::layoutReactionPills(metrics, reactionLayoutParams(ml.reactBarRect));

    for (int i = 0; i < emojis.size(); ++i) {
        if (!rects[i].visible) continue;
        const QRectF pill(rects[i].x, ml.reactBarRect.top(),
                          rects[i].width, ml.reactBarRect.height());
        if (!pill.contains(canvasPos)) continue;
        if (out) {
            out->emoji = emojis[i];
            out->count = counts[i];
            out->rect  = pill;
        }
        return true;
    }
    return false;
}

QString ChatPainter::hitTestReaction(const MessageLayout &ml, const QPointF &canvasPos) const
{
    ReactionPillHit hit;
    return reactionPillAt(ml, canvasPos, &hit) ? hit.emoji : QString();
}

// ─── Who reacted ───────────────────────────────────

QString ChatPainter::reactionSignature(const MessageLayout &ml) const
{
    return talq::reactionwho::signatureOf(ml.reactions, ml.reactionsSelf);
}

talq::reactionwho::Labels ChatPainter::reactionWhoLabels() const
{
    talq::reactionwho::Labels l;
    l.you         = tr("You");
    l.guest       = tr("Guest");
    l.deletedUser = tr("Deleted user");
    l.andMore     = tr("and %1 more");
    l.loading     = tr("Loading…");
    l.unavailable = tr("Couldn't load who reacted");
    l.noNames     = tr("No names to show");
    return l;
}

void ChatPainter::observeReactionHover(const MessageLayout &ml, const QPointF &canvasPos)
{
    // Cheap rejections first: this runs on every mouse move over the chat.
    if (!m_model || ml.isSystem || ml.messageId <= 0 || ml.reactions.isEmpty())
        return;
    if (!reactionPillAt(ml, canvasPos))
        return;
    m_reactionWho->request(m_model->conversationToken(), ml.messageId, reactionSignature(ml));
}

QString ChatPainter::reactionTipHtml(const MessageLayout &ml, const ReactionPillHit &hit)
{
    namespace rw = talq::reactionwho;
    const QString token = m_model ? m_model->conversationToken() : QString();
    const QString sig   = reactionSignature(ml);
    const rw::Labels labels = reactionWhoLabels();

    // Ask first (a no-op when the list is held and fresh), then read what is held:
    // a stale list is shown until the refreshed one replaces it, one whose pill has
    // since changed is not shown at all.
    m_reactionWho->request(token, ml.messageId, sig);
    const ReactionWhoService::Lookup look = m_reactionWho->lookup(token, ml.messageId, hit.emoji, sig);
    switch (look.state) {
    case ReactionWhoService::State::Ready:
        return rw::namesTipHtml(hit.emoji, hit.count, look.actors, m_myUserId, labels,
                                ml.reactionsSelf.contains(hit.emoji));
    case ReactionWhoService::State::Failed:
        return rw::noteTipHtml(hit.emoji, hit.count, labels.unavailable);
    case ReactionWhoService::State::Loading:
    case ReactionWhoService::State::None:
        break;
    }
    return rw::noteTipHtml(hit.emoji, hit.count, labels.loading);
}

void ChatPainter::showReactionTip(const MessageLayout &ml, const ReactionPillHit &hit,
                                  const QPoint &globalPos)
{
    // The pill's own rectangle: Qt hides the tooltip when the pointer leaves it.
    const QRect widgetRect = hit.rect.translated(0, -m_scrollY).toAlignedRect();
    m_reactionTip = ReactionTip{ m_model ? m_model->conversationToken() : QString(),
                                 ml.messageId, hit.emoji, globalPos };
    QToolTip::showText(globalPos, reactionTipHtml(ml, hit), this, widgetRect);
}

int ChatPainter::hitTestBodyCursor(const MessageLayout &ml, const QPointF &canvasPos) const
{
    if (!ml.bodyDoc || ml.bodyRect.isNull()) return -1;
    QPointF bodyLocal(canvasPos.x() - ml.bodyRect.x(), canvasPos.y() - ml.bodyRect.y());
    if (bodyLocal.x() < 0 || bodyLocal.y() < 0
        || bodyLocal.x() > ml.bodyRect.width() || bodyLocal.y() > ml.bodyRect.height())
        return -1;
    // A caret in a code block scrolled sideways: the offset added, and held at
    // the panel's edge beside it, so selecting works on what is shown.
    QPointF docPos;
    bodyDocPoint(ml, canvasPos, true, &docPos);
    return ml.bodyDoc->documentLayout()->hitTest(docPos, Qt::FuzzyHit);
}

bool ChatPainter::taskBoxAt(const MessageLayout &ml, const QPointF &canvasPos,
                            int *box, bool *checked) const
{
    using namespace talq::tasklist;
    if (!ml.bodyDoc || ml.bodyRect.isNull()) return false;

    TaskBoxGate g;
    g.own = ml.isOwn;
    g.system = ml.isSystem;
    g.messageId = ml.messageId;
    g.pending = ml.sendStatus == QLatin1String("sending")
                || ml.sendStatus == QLatin1String("failed");
    g.hasFile = ml.hasFile;
    g.pollId = ml.pollId;
    g.selectionMode = m_selectionMode;
    g.roomAllowsPosting = m_taskRoomAllowsPosting;
    g.noteToSelf = m_taskNoteToSelf;
    g.timestampSecs = ml.timestamp;
    g.nowSecs = QDateTime::currentSecsSinceEpoch();
    if (!taskBoxesTickable(g)) return false;

    const QPointF bodyLocal(canvasPos.x() - ml.bodyRect.x(), canvasPos.y() - ml.bodyRect.y());
    if (bodyLocal.x() < 0 || bodyLocal.y() < 0
        || bodyLocal.x() > ml.bodyRect.width() || bodyLocal.y() > ml.bodyRect.height())
        return false;
    QPointF docPos;
    if (!bodyDocPoint(ml, canvasPos, false, &docPos))
        return false;
    // ExactHit: the character UNDER the point, not the nearest caret position.
    const int pos = ml.bodyDoc->documentLayout()->hitTest(docPos, Qt::ExactHit);
    if (pos < 0) return false;
    const QTextBlock b = ml.bodyDoc->findBlock(pos);
    // Only a block the renderer numbered is a task item; its box is the first
    // character. A U+2610 typed anywhere else has no number.
    if (!b.isValid() || b.userState() < 0) return false;
    const QString t = b.text();
    int glyphLen = 0;
    bool isChecked = false;
    if (!t.isEmpty() && t.at(0).unicode() == kBoxOpen) {
        glyphLen = 1;
    } else if (t.size() >= 2 && t.at(0).unicode() == kBoxTicked
               && t.at(1).unicode() == kTextPresentation) {
        glyphLen = 2;
        isChecked = true;
    } else {
        return false;
    }
    // The glyph, and the space after it: the glyph alone is a ~10 px target.
    const int off = pos - b.position();
    if (off < 0 || off > glyphLen) return false;
    if (off == glyphLen && (t.size() <= glyphLen || t.at(glyphLen) != QLatin1Char(' ')))
        return false;
    *box = b.userState();
    *checked = isChecked;
    return true;
}

bool ChatPainter::isOnBodyText(const QPointF &canvasPos, int layoutIdx) const
{
    if (layoutIdx < 0 || layoutIdx >= m_layouts.size()) return false;
    const auto &ml = m_layouts[layoutIdx];
    if (ml.isSystem || !ml.bodyDoc || ml.bodyRect.isNull()) return false;
    return ml.bodyRect.contains(canvasPos);
}

void ChatPainter::copySelectedText()
{
    if (!m_textSelection.hasSelection()) return;
    auto range = m_textSelection.normalized();

    QStringList parts;
    for (int i = range.startIdx; i <= range.endIdx; ++i) {
        if (i < 0 || i >= m_layouts.size()) continue;
        const auto &ml = m_layouts[i];
        if (!ml.bodyDoc) continue;

        QTextCursor cursor(ml.bodyDoc.get());
        if (i == range.startIdx && i == range.endIdx) {
            cursor.setPosition(range.startPos);
            cursor.setPosition(range.endPos, QTextCursor::KeepAnchor);
        } else if (i == range.startIdx) {
            cursor.setPosition(range.startPos);
            cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        } else if (i == range.endIdx) {
            cursor.setPosition(0);
            cursor.setPosition(range.endPos, QTextCursor::KeepAnchor);
        } else {
            cursor.setPosition(0);
            cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        }

        // toPlainText, not selectedText(): selectedText keeps U+2028 for every
        // line break inside a block (a message line, a code line -- the layout
        // feeds "\n" as <br>), and only U+2029 was mapped here, so drag-copying
        // any multi-line text put LINE SEPARATOR characters on the clipboard,
        // which a terminal or editor shows as junk. toPlainText maps both.
        const QString text = cursor.selection().toPlainText();
        if (!text.isEmpty())
            parts.append(text);
    }

    if (!parts.isEmpty())
        QApplication::clipboard()->setText(parts.join(QStringLiteral("\n")));
}

int ChatPainter::layoutIndexAtY(qreal viewportY) const
{
    // Simple linear search (fine for <500 messages, binary search can come later)
    for (int i = 0; i < m_layouts.size(); ++i) {
        const auto &ml = m_layouts[i];
        if (viewportY >= ml.totalY && viewportY < ml.totalY + ml.totalHeight)
            return i;
    }
    return -1;
}

// The row a canvas point belongs to: layoutIndexAtY, except over an album, whose
// rows after the first take no height. There the point goes to the photo under it
// (its tile, its reaction pills, and on the last photo its caption and time), so
// a click, a menu, a hover or a selection acts on that one message; anywhere else
// in the block (the name, a gap) is the first row's, as it always was.
int ChatPainter::rowAt(const QPointF &canvasPos) const
{
    const int idx = layoutIndexAtY(canvasPos.y());
    if (idx < 0 || idx >= m_layouts.size() || m_layouts[idx].albumIndex != 0)
        return idx;
    const int n = m_layouts[idx].albumCount;
    for (int k = 0; k < n && idx + k < m_layouts.size(); ++k) {
        const MessageLayout &m = m_layouts[idx + k];
        if (m.albumIndex != k)
            break;
        if (m.fileRect.contains(canvasPos) || m.reactBarRect.contains(canvasPos)
            || m.bodyRect.contains(canvasPos) || m.timeRect.contains(canvasPos))
            return idx + k;
    }
    return idx;
}

QVector<talq::album::MediaItem> ChatPainter::albumPicturesFor(int messageId, int *position) const
{
    QVector<talq::album::MediaItem> out;
    if (position)
        *position = -1;
    if (messageId <= 0)
        return out;
    // By the MESSAGE, never by the file: the same file shared twice (sent again,
    // forwarded) would otherwise open the other album, or turn a photo on its own
    // into an album.
    for (int i = 0; i < m_layouts.size(); ++i) {
        const MessageLayout &ml = m_layouts[i];
        if (ml.messageId != messageId)
            continue;
        const int first = i - ml.albumIndex;
        if (ml.albumIndex < 0 || first < 0)
            break;                          // a photo on its own
        for (int k = 0; k < ml.albumCount && first + k < m_layouts.size(); ++k) {
            const MessageLayout &m = m_layouts[first + k];
            if (m.albumIndex != k)
                break;
            // Pictures only: the viewer cannot play a video (a video tile downloads, as before).
            if (!m.fileMime.startsWith(QLatin1String("image/")))
                continue;
            if (first + k == i && position)
                *position = int(out.size());
            out.append(talq::album::MediaItem{m.fileId, m.fileName, m.fileMime});
        }
        break;
    }
    return out;
}

// ═══════════════════════════════════════════════════════
// PAINT
// ═══════════════════════════════════════════════════════

void ChatPainter::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    // Background = bgPrimary + the soft warm ambient glow, rasterised once
    // per size/theme into m_ambientCache. Rebuilding a full-window
    // QRadialGradient on every paint (scroll, hover, cursor blink) was a
    // major CPU regression; a cached opaque pixmap blit is ~free.
    const QSize sz = size();
    if (!sz.isEmpty()) {
        // The cache is at device resolution (logical size x ratio) so the chat
        // pattern's fine lines are not blurred up on a scaled display; a change of
        // ratio changes the size and so rebuilds it.
        const qreal dpr = devicePixelRatioF();
        const QSize devSz = (QSizeF(sz) * dpr).toSize();
        if (m_ambientCache.size() != devSz) {
            m_ambientCache = QPixmap(devSz);
            m_ambientCache.setDevicePixelRatio(dpr);
            m_ambientCache.fill(m_theme.bgPrimary);
            QPainter cp(&m_ambientCache);
            cp.setRenderHint(QPainter::Antialiasing, true);
            if (m_theme.ambient.alpha() > 0) {
                QRadialGradient g(QPointF(sz.width() * 0.62, -sz.height() * 0.08),
                                  qMax(sz.width(), sz.height()) * 0.95);
                QColor edge = m_theme.ambient; edge.setAlpha(0);
                g.setColorAt(0.0, m_theme.ambient);
                g.setColorAt(1.0, edge);
                cp.fillRect(QRect(QPoint(0, 0), sz), g);
            }
            // The pattern: the theme's text colour, very faint, over the glow. The
            // tile is baked once per (pattern, ink, ratio); this is a handful of blits.
            if (m_chatPattern != ChatPattern::Kind::Plain) {
                ChatPattern::paint(cp, QSizeF(sz), m_chatPattern, m_theme.textPrimary,
                                   ChatPattern::inkAlpha(m_theme.theme == PainterTheme::Theme::Paper),
                                   dpr);
            }
        }
        p.drawPixmap(0, 0, m_ambientCache);
    } else {
        p.fillRect(QRectF(0, 0, width(), height()), m_theme.bgPrimary);
    }

    if (m_layouts.isEmpty()) {
        // Empty body. Show "No messages yet" only once the fetch is DONE; while
        // history is still loading, stay blank — the header's moving loading
        // line shows the activity (so there's no competing spinner here).
        // (1.0 audit: this used to be a bare `return` with zero feedback.)
        if (!m_modelLoading) {
            QFont lf; lf.setPixelSize(m_theme.fontSizeNormal);
            p.setFont(lf);
            p.setPen(m_theme.textSecondary);
            p.drawText(QRectF(0, height() / 2.0 - 11.0, width(), 22.0),
                       Qt::AlignCenter, tr("No messages yet"));
        }
        return;
    }

    qreal vpTop = m_scrollY;
    qreal vpBottom = m_scrollY + height();
    qreal offsetY = -m_scrollY;

    // One-Signal Rule: inside the message flow the unread state is carried
    // solely by the "New messages" separator pill. The former full-viewport
    // teal wash was a large competing teal fill and has been removed.
    //
    // The one other place a count shows is the jump-to-bottom control
    // (paintJumpToBottom), and it is not a second marker in the flow. It answers
    // a different question from the separator -- the separator marks where the
    // unread began when the conversation was opened, the count tallies what has
    // arrived since the view was last at the bottom -- and it sits on the control
    // that resolves it instead of painting the flow. See DESIGN.md,
    // "Jump-to-bottom control".

    for (int i = 0; i < m_layouts.size(); ++i) {
        const auto &ml = m_layouts[i];

        // An album's later rows take no height: they are on screen with their block.
        const bool inAlbum = ml.albumIndex >= 0;
        const qreal rowTop = ml.albumIndex > 0 ? ml.albumRect.top() : ml.totalY;
        const qreal rowBottom = ml.albumIndex > 0 ? ml.albumRect.bottom()
                                                  : ml.totalY + ml.totalHeight;
        if (rowBottom < vpTop || rowTop > vpBottom)
            continue;

        // These addresses are on screen: the service decides what to ask the
        // server (observe() only queues, so painting never opens a socket).
        if (!ml.previewUrls.isEmpty())
            m_linkPreviews->observe(ml.previewUrls);

        // Selection row highlight (painted as background, before message). A
        // photo of an album is marked on its own tile instead (paintAlbumTileMarks).
        if (m_selectionMode && !inAlbum && m_selectedIds.contains(ml.messageId)) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(m_theme.accent.red(), m_theme.accent.green(),
                              m_theme.accent.blue(), 30));
            p.drawRect(QRectF(0, ml.totalY + offsetY, width(), ml.totalHeight));
        }

        if (ml.showUnreadSep)
            paintUnreadSep(&p, ml, offsetY);

        if (ml.showDateSep)
            paintDateSep(&p, ml, offsetY);

        // The bubble behind an album's block, under every photo of it.
        if (ml.albumIndex == 0)
            paintAlbumFrame(&p, ml, offsetY);

        if (ml.isSystem)
            paintSystemMessage(&p, ml, offsetY);
        else if (ml.isOwn)
            paintOwnMessage(&p, ml, offsetY);
        else
            paintOtherMessage(&p, ml, offsetY);

        // Link-preview cards: one call here, after the row, for the same reason
        // the code chips are (the two message painters duplicate the body paint).
        if (!ml.linkCards.isEmpty())
            paintLinkCards(&p, ml, offsetY);
        if (!ml.transcriptBarRect.isNull())
            paintTranscriptBar(&p, ml, offsetY);

        // A photo of an album: the jump highlight and the selection mark go on
        // its own tile, never on the whole block.
        if (inAlbum)
            paintAlbumTileMarks(&p, ml, offsetY);

        // Selection checkbox (painted ON TOP of message content)
        if (m_selectionMode && !ml.isSystem && !inAlbum) {
            qreal ckSize = 24;
            // Far right of the chat row
            qreal ckX = width() - ckSize - 12;
            qreal ckY = ml.totalY + offsetY + (ml.totalHeight - ckSize) / 2.0;
            paintSelectionCheck(&p, QRectF(ckX, ckY, ckSize, ckSize),
                                m_selectedIds.contains(ml.messageId));
        }

        if (!m_selectionMode && i == m_hoveredIndex && !ml.isSystem
            && ml.sendStatus != QLatin1String("sending")
            && ml.sendStatus != QLatin1String("failed"))
            paintHoverBar(&p, ml, offsetY);

        // Code-block copy chips: ONE call here, after the row, rather than in
        // paintOwnMessage and paintOtherMessage (which duplicate the body paint
        // block verbatim -- a chip put in one would be missing from the other).
        // Shown for the hovered row, and for a row whose chip is still ticking.
        if (!m_selectionMode && !ml.isSystem
            && (i == m_hoveredIndex
                || (m_chipCopied.valid() && ml.messageId == m_chipCopied.messageId)))
            paintCodeChips(&p, ml, offsetY);
    }

    // ── Scrollbar thumb ──
    if (m_contentHeight > height()) {
        qreal viewH = height();
        qreal thumbH = qMax(20.0, (viewH / m_contentHeight) * viewH);
        qreal maxScroll = m_contentHeight - viewH;
        qreal thumbY = (m_scrollY / maxScroll) * (viewH - thumbH);

        qreal scrollbarW = 4;
        qreal scrollbarX = width() - scrollbarW - 2;

        p.setPen(Qt::NoPen);
        QColor thumbColor = m_theme.textMuted;
        thumbColor.setAlphaF(0.3f);
        p.setBrush(thumbColor);
        p.drawRoundedRect(QRectF(scrollbarX, thumbY, scrollbarW, thumbH), 2, 2);
    }

    // Floats above everything, including the scrollbar's column (it is inset to
    // stay clear of it).
    paintJumpToBottom(&p);

    if (m_trackedMessage != 0)
        QMetaObject::invokeMethod(this, &ChatPainter::reportTrackedCard, Qt::QueuedConnection);
}

// ─── Date separator ─────────────────────────────────

void ChatPainter::paintDateSep(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    QRectF pill = ml.dateSepRect.translated(0, offsetY);

    p->setPen(Qt::NoPen);
    p->setBrush(m_theme.bgSurface);
    p->drawRoundedRect(pill, pill.height() / 2.0, pill.height() / 2.0);

    p->setPen(m_theme.textSecondary);
    p->setFont(m_theme.dateSepFont());
    p->drawText(pill, Qt::AlignCenter, ml.dateString);
}

void ChatPainter::paintUnreadSep(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    if (!ml.showUnreadSep || ml.unreadSepRect.isEmpty()) return;

    QRectF strip = ml.unreadSepRect.translated(0, offsetY);

    QFont pillFont = m_theme.dateSepFont();
    QFontMetrics fm(pillFont);
    QString text = tr("New messages");
    int textW = fm.horizontalAdvance(text);
    int pillW = textW + 20;

    qreal cy = strip.center().y();

    // Teal accent line across the full strip.
    p->setPen(QPen(m_theme.accent, 1));
    p->drawLine(QPointF(strip.left(), cy), QPointF(strip.right(), cy));

    // Centered pill with teal text over the conversation background.
    QRectF pill((strip.width() - pillW) / 2.0 + strip.left(),
                cy - PainterTheme::unreadPillHeight / 2.0,
                pillW, PainterTheme::unreadPillHeight);
    p->setPen(Qt::NoPen);
    p->setBrush(m_theme.bgPrimary);
    p->drawRoundedRect(pill, pill.height() / 2.0, pill.height() / 2.0);

    p->setPen(m_theme.accentText);   // 11px label on the bgPrimary pill
    p->setFont(pillFont);
    p->drawText(pill, Qt::AlignCenter, text);
}

// ─── System message ─────────────────────────────────

void ChatPainter::paintSystemMessage(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    QRectF r = ml.bodyRect.translated(0, offsetY);
    p->setPen(m_theme.systemMsg);
    p->setFont(m_theme.systemFont());

    // Strip the markup from a system message (they're usually plain) AND decode
    // its entities: bodyHtml is HTML-escaped, so a display name like R&D used to
    // paint as "R&amp;D". This runs on every paint, hence the cheap form -- no
    // QTextDocument here.
    QString plain = talq::plainTextFromInlineHtml(ml.bodyHtml);
    // Append the time so SERVICE messages (missed calls, call started/ended,
    // joins/leaves, "created the conversation", etc.) show WHEN they happened —
    // they previously rendered with no timestamp at all. bodyRect is full-width
    // and the line stays centred, so the time just rides along after a dot.
    if (!ml.timeString.isEmpty())
        plain += QStringLiteral("  ·  ") + ml.timeString;
    p->drawText(r, Qt::AlignHCenter | Qt::AlignVCenter, plain);
}

// ─── Own message ────────────────────────────────────

void ChatPainter::paintOwnMessage(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    // Avatar (non-grouped)
    if (!ml.isGrouped && !ml.avatarRect.isNull()) {
        QRectF ar = ml.avatarRect.translated(0, offsetY);
        QImage avatarImg = fetchAvatar(m_myUserId);
        if (!avatarImg.isNull()) {
            p->drawImage(ar, avatarImg);
        } else {
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.accent);
            p->drawEllipse(ar);
            QFont letterFont;
            letterFont.setPixelSize(14);
            letterFont.setWeight(QFont::DemiBold);
            p->setFont(letterFont);
            p->setPen(m_theme.inkOn(m_theme.accent));   // scored against the fill
            p->drawText(ar, Qt::AlignCenter, QStringLiteral("Me"));
        }
    }

    // Bubble background
    if (!ml.bubbleRect.isNull()) {
        QRectF bubble = ml.bubbleRect.translated(0, offsetY);
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.bgMessageOwn);
        p->drawRoundedRect(bubble, PainterTheme::radiusNormal, PainterTheme::radiusNormal);
        if (ml.messageId == m_highlightMessageId && m_highlightTimer && m_highlightTimer->isActive()) {
            p->fillRect(bubble, QColor(m_theme.accent.red(), m_theme.accent.green(),
                                       m_theme.accent.blue(), 50));
        }
    }

    // Sending state opacity
    qreal oldOpacity = p->opacity();
    if (ml.sendStatus == QLatin1String("sending"))
        p->setOpacity(0.6);

    // Reply quote
    if (!ml.replyToText.isEmpty())
        paintReplyQuote(p, ml, offsetY);

    // File attachment
    if (ml.hasFile && !ml.fileRect.isNull())
        paintFileAttachment(p, ml, offsetY);

    // Poll card (see paintPollCard for why it is not interactive here)
    paintPollCard(p, ml, offsetY);
    if (!ml.sticker.isEmpty())
        paintSticker(p, ml, offsetY);

    // Body text, its selection highlight, its emoji (paintMessageBody)
    paintMessageBody(p, ml, offsetY);

    // Reactions
    if (!ml.reactions.isEmpty() && !ml.reactBarRect.isNull())
        paintReactions(p, ml, offsetY);

    // Timestamp + read status (draw once, not twice). In an album only the last
    // photo has one.
    if (ml.imageBubble) {
        paintImageTimeOverlay(p, ml, offsetY);
    } else if (!ml.timeRect.isNull()) {
        QRectF tr = ml.timeRect.translated(0, offsetY);
        QColor timeColor = m_theme.textTime;   // warm, No-Gray (was white-alpha)

        QString timeLabel = ml.lastEditTimestamp > 0
            ? QStringLiteral("(edited) ") + ml.timeString
            : ml.timeString;
        QString timeText = ml.sendStatus == QLatin1String("sending")
            ? ChatPainter::tr("Sending...") : timeLabel;   // qualified: local QRectF `tr` shadows QObject::tr

        // Determine status icon — ◉ read (green), ○ delivered (muted)
        QString statusChar;
        QColor statusColor = timeColor;
        if (ml.sendStatus == QLatin1String("failed")) {
            statusColor = m_theme.danger;
            timeColor = m_theme.danger;
            statusChar = QStringLiteral("\u26A0");  // ⚠ warning
        } else if (ml.sendStatus != QLatin1String("sending")) {
            // Withhold the READ distinction when the user has turned off sharing
            // their read status server-side; DELIVERED still shows, so the send
            // confirmation is never lost. See ChatPainter::setShowReadStatus.
            const bool showRead = ml.isRead && m_showReadStatus;
            statusColor = showRead ? m_theme.accent : timeColor;
            statusChar = showRead ? QStringLiteral("\u25C9") : QStringLiteral("\u25CB");  // ◉ read, ○ delivered
        }

        QFont statusFont = m_theme.timeFont();
        statusFont.setPixelSize(12);
        int sw = statusChar.isEmpty() ? 0 : QFontMetrics(statusFont).horizontalAdvance(statusChar) + 4;

        // Draw time (shifted left to make room for icon)
        QRectF timeArea = tr.adjusted(0, 0, -sw, 0);
        p->setPen(timeColor);
        p->setFont(m_theme.timeFont());
        p->drawText(timeArea, Qt::AlignRight | Qt::AlignVCenter, timeText);

        // Draw status icon
        if (!statusChar.isEmpty()) {
            QRectF sr(tr.right() - sw + 2, tr.top(), sw - 2, tr.height());
            p->setPen(statusColor);
            p->setFont(statusFont);
            p->drawText(sr, Qt::AlignCenter, statusChar);
        }
    }

    p->setOpacity(oldOpacity);
}

// ─── Other person's message ─────────────────────────

void ChatPainter::paintOtherMessage(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    // Bubble background
    if (!ml.bubbleRect.isNull()) {
        QRectF bubble = ml.bubbleRect.translated(0, offsetY);
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.bgSurface);   // Ladder Rule: other-bubble = Ink Surface
        p->drawRoundedRect(bubble, PainterTheme::radiusNormal, PainterTheme::radiusNormal);
        if (ml.messageId == m_highlightMessageId && m_highlightTimer && m_highlightTimer->isActive()) {
            p->fillRect(bubble, QColor(m_theme.accent.red(), m_theme.accent.green(),
                                       m_theme.accent.blue(), 50));
        }
    }

    // Avatar (non-grouped)
    if (!ml.isGrouped && !ml.avatarRect.isNull()) {
        QRectF ar = ml.avatarRect.translated(0, offsetY);
        QImage avatarImg = fetchAvatar(ml.actorId);

        if (!avatarImg.isNull()) {
            // Draw the circular avatar image
            p->drawImage(ar, avatarImg);
        } else {
            // Fallback: colored circle with initial
            QColor avatarColor = PainterTheme::authorColor(ml.actorId);
            p->setPen(Qt::NoPen);
            p->setBrush(avatarColor);
            p->drawEllipse(ar);

            QFont letterFont;
            letterFont.setPixelSize(14);
            letterFont.setWeight(QFont::DemiBold);
            p->setFont(letterFont);
            p->setPen(m_theme.inkOn(avatarColor));   // No-Gray: ink scored against the actual fill
            QString letter = ml.actorName.isEmpty()
                ? QStringLiteral("?")
                : ml.actorName.left(1).toUpper();
            p->drawText(ar, Qt::AlignCenter, letter);
        }
    }

    // Author name (non-grouped, above bubble) + optional TalQ tag
    if (!ml.isGrouped && !ml.nameRect.isNull()) {
        QRectF nr = ml.nameRect.translated(0, offsetY);
        // authorInk, not authorColor: the raw identity hue is calibrated for
        // an avatar FILL and measures 2.09-3.31:1 as NAME TEXT. Same hue and
        // same palette entry (both go through authorPaletteIndex, so the name
        // always matches the avatar beside it), at a readable lightness.
        // Note the ground: this name is drawn ABOVE bubbleRect, so it sits on
        // bgPrimary + the ambient wash, which is what authorInk corrects for.
        p->setPen(m_theme.authorInk(ml.actorId));
        p->setFont(m_theme.nameFont());
        p->drawText(nr, Qt::AlignLeft | Qt::AlignVCenter, ml.actorName);

        // The app this message was sent with (its own stamp, core/ClientRef.h), not the
        // person's last TalQ hello: that one would label a message from another app too.
        {
            const QString info = ml.sentWith;
            if (!info.isEmpty()) {
                QFontMetricsF fm(m_theme.nameFont());
                qreal nameW = fm.horizontalAdvance(ml.actorName);
                // In pixels: nameFont() is pixel-sized, so pointSizeF() is -1
                // and "pointSizeF() - 1.5, at least 7" was always a fixed 7 pt
                // that ignored the font scale. 2 px smaller than the name.
                QFont tagFont = m_theme.nameFont();
                tagFont.setPixelSize(qMax(9, m_theme.fontSizeSmall - 2));
                p->setFont(tagFont);
                p->setPen(m_theme.textMuted);
                QRectF tagRect = nr.adjusted(nameW + 8, 0, 200, 0);
                p->drawText(tagRect, Qt::AlignLeft | Qt::AlignVCenter,
                            QStringLiteral("· ") + info);
            }
        }
    }

    // Reply quote
    if (!ml.replyToText.isEmpty())
        paintReplyQuote(p, ml, offsetY);

    // File attachment
    if (ml.hasFile && !ml.fileRect.isNull())
        paintFileAttachment(p, ml, offsetY);

    // Poll card (see paintPollCard for why it is not interactive here)
    paintPollCard(p, ml, offsetY);
    if (!ml.sticker.isEmpty())
        paintSticker(p, ml, offsetY);

    // Body text, its selection highlight, its emoji (paintMessageBody)
    paintMessageBody(p, ml, offsetY);

    // Reactions
    if (!ml.reactions.isEmpty() && !ml.reactBarRect.isNull())
        paintReactions(p, ml, offsetY);

    // Time (inside bubble, below body — or floated over the image)
    if (ml.imageBubble) {
        paintImageTimeOverlay(p, ml, offsetY);
    } else if (!ml.timeRect.isNull()) {
        QRectF tr = ml.timeRect.translated(0, offsetY);
        p->setPen(m_theme.textTime);
        p->setFont(m_theme.timeFont());
        QString timeLabel = ml.lastEditTimestamp > 0
            ? QStringLiteral("(edited) ") + ml.timeString
            : ml.timeString;
        p->drawText(tr, Qt::AlignRight | Qt::AlignVCenter, timeLabel);
    }
}

// ─── Sticker ───────────────────────────────────────

void ChatPainter::paintSticker(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    const QRectF r = ml.stickerRect.translated(0, offsetY);
    if (ml.messageId == m_highlightMessageId && m_highlightTimer && m_highlightTimer->isActive()) {
        p->setPen(Qt::NoPen);
        p->setBrush(QColor(m_theme.accent.red(), m_theme.accent.green(), m_theme.accent.blue(), 50));
        p->drawRoundedRect(r, PainterTheme::radiusNormal, PainterTheme::radiusNormal);
    }
    const QPixmap pm = talq::stickers::Store::instance().pixmap(ml.sticker, qRound(r.width() * devicePixelRatioF()));
    if (pm.isNull()) return;
    p->save();
    p->setRenderHint(QPainter::SmoothPixmapTransform, true);
    p->drawPixmap(r, pm, QRectF(pm.rect()));
    p->restore();
}

// ─── Message body ──────────────────────────────────
// The body document, the text selection over it, its emoji and the scrollbars
// of its wide code blocks. Both message painters call this: they used to carry
// the body paint twice, verbatim.

void ChatPainter::paintMessageBody(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    if (!ml.bodyDoc)
        return;

    const QVector<CodeScroll> scrolls = codeScrollsFor(ml);

    p->save();
    QRectF bodyR = ml.bodyRect.translated(0, offsetY);
    p->translate(bodyR.topLeft());
    QAbstractTextDocumentLayout::PaintContext ctx;
    ctx.palette.setColor(QPalette::Text, m_theme.textPrimary);
    ctx.clip = QRectF(0, 0, bodyR.width(), bodyR.height());

    // Text selection highlight
    if (m_textSelection.hasSelection()) {
        auto range = m_textSelection.normalized();
        int layoutIdx = &ml - m_layouts.constData();
        if (layoutIdx >= range.startIdx && layoutIdx <= range.endIdx) {
            QTextCursor cursor(ml.bodyDoc.get());
            if (layoutIdx == range.startIdx && layoutIdx == range.endIdx) {
                cursor.setPosition(range.startPos);
                cursor.setPosition(range.endPos, QTextCursor::KeepAnchor);
            } else if (layoutIdx == range.startIdx) {
                cursor.setPosition(range.startPos);
                cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
            } else if (layoutIdx == range.endIdx) {
                cursor.setPosition(0);
                cursor.setPosition(range.endPos, QTextCursor::KeepAnchor);
            } else {
                cursor.setPosition(0);
                cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
            }
            QAbstractTextDocumentLayout::Selection sel;
            sel.cursor = cursor;
            QTextCharFormat fmt;
            fmt.setBackground(QColor(m_theme.accent.red(), m_theme.accent.green(),
                                     m_theme.accent.blue(), 77));
            sel.format = fmt;
            ctx.selections.append(sel);
        }
    }

    QAbstractTextDocumentLayout *lay = ml.bodyDoc->documentLayout();
    if (scrolls.isEmpty()) {
        lay->draw(p, ctx);
    } else {
        // A code block wider than its panel is ONE document with the rest of
        // the message, laid out unwrapped, so it is drawn in two passes. ctx.clip
        // only culls blocks (and only vertically); it is the painter's clip that
        // keeps a line inside its panel.
        //
        // 1. The whole body except, for each wide block, the band from its
        //    panel's left edge to the body's right edge: its unshifted lines run
        //    on through the copy chip's gutter, which must stay clear.
        const QPointF origin = ml.bodyRect.topLeft();
        {
            QPainterPath keep;
            keep.setFillRule(Qt::OddEvenFill);
            keep.addRect(QRectF(0, 0, bodyR.width(), bodyR.height()));
            for (const CodeScroll &s : scrolls) {
                const QRectF panel = s.panel.translated(-origin);
                keep.addRect(QRectF(panel.left(), panel.top(),
                                    bodyR.width() - panel.left(), panel.height()));
            }
            p->save();
            p->setClipPath(keep, Qt::IntersectClip);
            lay->draw(p, ctx);
            p->restore();
        }
        // 2. Each wide block in its panel, moved left by its offset. The panel is
        //    filled first with the block's own brush: Qt's fill for an unwrapped
        //    block ends at its widest line, which scrolled all the way left (the
        //    end pad) stops short of the panel's right edge. In document
        //    coordinates the visible part is [offset, offset + width], which is
        //    the cull rect, so only this block is drawn and its selection
        //    highlight is cut to what shows.
        for (const CodeScroll &s : scrolls) {
            const QRectF panel = s.panel.translated(-origin);
            p->save();
            p->setClipRect(panel, Qt::IntersectClip);
            p->fillRect(panel, ml.bodyDoc->findBlock(s.blockPosition).blockFormat().background());
            p->translate(-s.offset, 0);
            QAbstractTextDocumentLayout::PaintContext shifted = ctx;
            shifted.clip = panel.translated(s.offset, 0);
            lay->draw(p, shifted);
            p->restore();
        }
    }
    p->restore();

    paintMessageEmojis(p, ml, offsetY);
    paintCodeScrollBars(p, ml, scrolls, offsetY);
}

// ─── Image timestamp overlay (edge-to-edge image bubbles) ─────
// The timestamp floats over the bottom-right of a flush photo on a dark scrim
// so it stays legible against any image content. Mirrors the in-bubble time +
// read-status geometry, just on a pill instead of bare text.
void ChatPainter::paintImageTimeOverlay(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    if (ml.timeRect.isNull()) return;
    const QRectF tr = ml.timeRect.translated(0, offsetY);

    const QString timeLabel = ml.lastEditTimestamp > 0
        ? QStringLiteral("(edited) ") + ml.timeString : ml.timeString;
    const QString timeText = ml.sendStatus == QLatin1String("sending")
        ? ChatPainter::tr("Sending...") : timeLabel;   // qualified: local QRectF `tr` shadows QObject::tr

    const QColor onScrim(248, 248, 248);   // near-white ink on the dark scrim
    QString statusChar;
    QColor statusColor = onScrim;
    if (ml.sendStatus == QLatin1String("failed")) {
        statusChar = QStringLiteral("⚠");
        statusColor = m_theme.danger;
    } else if (ml.isOwn && ml.sendStatus != QLatin1String("sending")) {
        // Withhold the READ distinction when the user has turned off sharing
        // their read status server-side; DELIVERED still shows, so the send
        // confirmation is never lost. See ChatPainter::setShowReadStatus.
        const bool showRead = ml.isRead && m_showReadStatus;
        statusChar = showRead ? QStringLiteral("◉") : QStringLiteral("○");
        statusColor = showRead ? m_theme.accent : onScrim;
    }

    QFont timeFont = m_theme.timeFont();
    QFont statusFont = timeFont;
    statusFont.setPixelSize(12);
    const int sw = statusChar.isEmpty() ? 0
                 : QFontMetrics(statusFont).horizontalAdvance(statusChar) + 4;

    // Scrim pill, sized to the time rect and kept inside the image (the layout
    // anchored timeRect 8px in from the image's bottom-right corner).
    const QRectF scrim = tr.adjusted(-8, -3, 8, 3);
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    p->setPen(Qt::NoPen);
    // Dark scrim works over any photo in any theme; alpha tuned so a near-white
    // time on it stays legible even over a light/white image (Paper theme).
    p->setBrush(QColor(0, 0, 0, 150));
    p->drawRoundedRect(scrim, scrim.height() / 2.0, scrim.height() / 2.0);

    // Time text (right-aligned, leaving room for the status icon)
    p->setPen(onScrim);
    p->setFont(timeFont);
    p->drawText(tr.adjusted(0, 0, -sw, 0), Qt::AlignRight | Qt::AlignVCenter, timeText);

    // Read/sent status icon at the right end
    if (!statusChar.isEmpty()) {
        const QRectF sr(tr.right() - sw + 2, tr.top(), sw - 2, tr.height());
        p->setPen(statusColor);
        p->setFont(statusFont);
        p->drawText(sr, Qt::AlignCenter, statusChar);
    }
    p->restore();
}

// ─── Reply quote (shared between own and other) ─────

void ChatPainter::paintReplyQuote(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    QRectF qr = ml.quoteRect.translated(0, offsetY);
    if (qr.isNull()) return;

    // Background
    QColor quoteBg = m_theme.textPrimary;        // warm-tinted inset, No-Gray
    quoteBg.setAlpha(m_darkMode ? 14 : 16);
    p->setPen(Qt::NoPen);
    p->setBrush(quoteBg);
    p->drawRoundedRect(qr, PainterTheme::radiusSmall, PainterTheme::radiusSmall);

    // Full 1px hairline (side-stripe ban: no >1px colored left bar). The
    // warm bg inset + accent author text already identify the quote.
    p->setPen(QPen(m_theme.divider, 1));
    p->setBrush(Qt::NoBrush);
    p->drawRoundedRect(qr, PainterTheme::radiusSmall, PainterTheme::radiusSmall);

    // A quoted sticker: its picture first, then who sent it and its name.
    qreal textLeft = qr.left() + 10;
    if (!ml.replyToSticker.isEmpty()) {
        const qreal side = qr.height() - 6;
        const QRectF at(qr.left() + 6, qr.top() + 3, side, side);
        const QPixmap pm = talq::stickers::Store::instance().pixmap(ml.replyToSticker, qRound(side * devicePixelRatioF()));
        p->setRenderHint(QPainter::SmoothPixmapTransform);
        if (!pm.isNull()) p->drawPixmap(at, pm, QRectF(pm.rect()));
        textLeft = at.right() + 6;
    }
    const qreal textW = qr.right() - 8 - textLeft;

    // Author name
    QFont tinyFont = m_theme.timeFont();
    tinyFont.setWeight(QFont::DemiBold);
    p->setFont(tinyFont);
    // Per-ground: the quote inset sits on YOUR bubble or the peer's, and the
    // two are different fills. accentText is calibrated for chrome and only
    // reaches 4.39 on the own-bubble inset, so this uses the pair tuned for
    // the actual insets.
    p->setPen(ml.isOwn ? m_theme.quoteInkOwn : m_theme.quoteInkPeer);
    QRectF authorR(textLeft, qr.top() + 4, textW, QFontMetrics(tinyFont).height());
    p->drawText(authorR, Qt::AlignLeft | Qt::AlignVCenter, ml.replyToAuthor);

    // Reply text (truncated, single line)
    p->setFont(m_theme.timeFont());
    p->setPen(m_theme.textSecondary);
    QRectF textR(textLeft, authorR.bottom() + 1, textW, QFontMetrics(m_theme.timeFont()).height());
    // replyToText is the parent's RAW text with its {placeholders} and code
    // fences already resolved (ReplyToTextRole -> Message::quoteText), not HTML:
    // a tag strip here only ever deleted what the author typed between < and >.
    // One line, so a multi-line quote is not drawn as several (elidedText keeps
    // the newline).
    QString truncated = ml.replyToText;
    truncated.replace(QLatin1String("\r\n"), QLatin1String(" "));
    truncated.replace(QLatin1Char('\n'), QLatin1Char(' '));
    truncated.replace(QLatin1Char('\r'), QLatin1Char(' '));
    QFontMetrics fm(m_theme.timeFont());
    truncated = fm.elidedText(truncated, Qt::ElideRight, qRound(textR.width()));
    p->drawText(textR, Qt::AlignLeft | Qt::AlignVCenter, truncated);
}

// ─── File attachment ────────────────────────────────


// Poll card — the question, then one row: "Vote" until the user has voted, after that the
// answer that leads (or won) with its share filling the row, as in the poll window.
//
// Deliberately NOT an interactive in-bubble surface. The chat is laid out once
// and scrolled, so a row whose height changed when someone voted would reflow
// history under the reader; and painting option rows, hover states and
// hit-testing into the bubble is exactly the shape that produced the
// reaction-pill hit-test drift this codebase already had to fix once. The
// options, counts and voting live in a dialog that a click anywhere on the card
// opens, which keeps the row a predictable height and keeps voting off the paint path.
void ChatPainter::paintPollCard(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    if (ml.pollId <= 0 || ml.pollRect.isNull()) return;
    const QString token = m_model ? m_model->conversationToken() : QString();
    m_polls->observe(token, ml.pollId);      // only queues
    const talq::PollCard card = m_polls->lookup(token, ml.pollId);

    const QRectF pr = ml.pollRect.translated(0, offsetY);
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    // The same quiet well as a transcript's, so it sits in either bubble.
    QColor well = m_theme.isLight ? m_theme.textPrimary : m_theme.bgPrimary;
    well.setAlphaF(m_theme.isLight ? 0.05f : 0.5f);
    QColor edge = m_theme.textMuted;
    edge.setAlphaF(0.45f);
    p->setBrush(well);
    p->setPen(QPen(edge, 1.0));
    p->drawRoundedRect(pr.adjusted(0.5, 0.5, -0.5, -0.5), 10, 10);

    // The icon.
    const QRectF tile(pr.left() + kPollCardPad, pr.top() + kPollCardPad, kPollIconSize, kPollIconSize);
    p->setPen(Qt::NoPen);
    p->setBrush(m_theme.accentSoft);
    p->drawRoundedRect(tile, 9, 9);
    VectorIcons::draw(*p, QStringLiteral("poll"), tile.adjusted(7, 7, -7, -7), m_theme.accentSoftInk);

    // The question, beside it.
    QFont qf = m_theme.bodyFont();
    qf.setBold(true);
    const QFontMetricsF qfm(qf);
    const qreal qLeft = tile.right() + kPollCardGap;
    const qreal rowTop = pr.bottom() - kPollCardPad - QFontMetrics(m_theme.timeFont()).height() - 6.0 - kPollRowHeight;
    const QRectF qr(qLeft, tile.top(), pr.right() - kPollCardPad - qLeft, rowTop - kPollCardGap - tile.top());
    p->setPen(m_theme.textPrimary);
    drawTwoLines(p, qf, ml.pollQuestion, qr);

    // The row.
    const QRectF row(pr.left() + kPollCardPad, rowTop, pr.width() - 2 * kPollCardPad, kPollRowHeight);
    const bool open = card.kind == talq::PollCard::Kind::Vote || card.kind == talq::PollCard::Kind::Unknown;
    QFont rf = m_theme.bodyFont();
    if (open) {
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.accentSoft);
        p->drawRoundedRect(row, 8, 8);
        rf.setBold(true);
        p->setFont(rf);
        p->setPen(m_theme.accentSoftInk);
        p->drawText(row, Qt::AlignCenter, card.kind == talq::PollCard::Kind::Vote ? tr("Vote") : tr("Open the poll"));
    } else {
        QPainterPath shape;
        shape.addRoundedRect(row.adjusted(0.5, 0.5, -0.5, -0.5), 8, 8);
        QColor ground = m_theme.textPrimary;
        ground.setAlphaF(0.05f);
        p->fillPath(shape, ground);
        if (card.share > 0.0) {
            p->save();
            p->setClipPath(shape, Qt::IntersectClip);
            QColor fill = card.mine ? m_theme.accent : m_theme.textPrimary;
            fill.setAlphaF(card.mine ? 0.24f : 0.10f);
            p->fillRect(QRectF(row.left(), row.top(), row.width() * card.share, row.height()), fill);
            p->restore();
        }
        qreal left = row.left() + 12, right = row.right() - 12;
        if (card.mine) {
            const QRectF disc(left, row.center().y() - 8, 16, 16);
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.accent);
            p->drawEllipse(disc);
            p->setPen(QPen(m_theme.controlInk, 1.9, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p->setBrush(Qt::NoBrush);
            p->drawPolyline(QPolygonF({disc.topLeft() + QPointF(4.4, 8.3), disc.topLeft() + QPointF(7.0, 11.0),
                                       disc.topLeft() + QPointF(11.8, 5.4)}));
            left = disc.right() + 8;
        }
        rf.setWeight(card.ended ? QFont::DemiBold : QFont::Normal);
        p->setPen(m_theme.textPrimary);
        if (card.kind == talq::PollCard::Kind::Answer) {
            QFont nf = m_theme.bodyFont();
            nf.setBold(true);
            const QString percent = QStringLiteral("%1%").arg(qRound(card.share * 100));
            const qreal w = QFontMetricsF(nf).horizontalAdvance(percent) + 2;
            p->setFont(nf);
            p->drawText(QRectF(right - w, row.top(), w, row.height()), Qt::AlignRight | Qt::AlignVCenter, percent);
            right -= w + 10;
        }
        p->setFont(rf);
        const QString says = card.kind == talq::PollCard::Kind::Nobody ? tr("No votes") : card.answer;
        p->drawText(QRectF(left, row.top(), right - left, row.height()), Qt::AlignLeft | Qt::AlignVCenter,
                    QFontMetricsF(rf).elidedText(says, Qt::ElideRight, right - left));
    }

    // The line under it.
    QColor quiet = m_theme.textPrimary;
    quiet.setAlphaF(0.72f);
    p->setPen(quiet);
    p->setFont(m_theme.timeFont());
    const QRectF foot(row.left() + 1, row.bottom() + 6.0, row.width() - 2, pr.bottom() - kPollCardPad - row.bottom() - 6.0);
    p->drawText(foot, Qt::AlignLeft | Qt::AlignVCenter,
                QFontMetricsF(m_theme.timeFont()).elidedText(card.foot.isEmpty() ? tr("Poll") : card.foot,
                                                             Qt::ElideRight, foot.width()));
    p->restore();
}

// At most two lines, the second cut with an ellipsis; centred in `r` when there is but one.
void ChatPainter::drawTwoLines(QPainter *p, const QFont &font, const QString &text, const QRectF &r)
{
    const QFontMetricsF fm(font);
    QTextLayout layout(text.simplified(), font);
    QStringList lines;
    layout.beginLayout();
    while (lines.size() < 2) {
        QTextLine line = layout.createLine();
        if (!line.isValid()) break;
        line.setLineWidth(r.width());
        lines << (lines.size() == 1 ? fm.elidedText(layout.text().mid(line.textStart()), Qt::ElideRight, r.width())
                                    : layout.text().mid(line.textStart(), line.textLength()));
    }
    layout.endLayout();
    p->setFont(font);
    const qreal lineH = fm.lineSpacing();
    qreal y = r.top() + qMax<qreal>(0, (r.height() - lineH * lines.size()) / 2.0);
    for (const QString &line : std::as_const(lines)) {
        p->drawText(QRectF(r.left(), y, r.width(), lineH), Qt::AlignLeft | Qt::AlignVCenter, line);
        y += lineH;
    }
}


// The Transcribe control under a voice message's card: one line in the time font.
// Idle ("Transcribe") and a hidden transcript ("Show transcript") are one action
// over the whole line; otherwise a label on the left and the action word on the
// right, with "Transcribe again" at the far right once there is a transcript.
// The ink is the audio card's own: the label in the text colour at 72 % (as the
// audio clock), the action words in accentText (as the play ring), both already
// used on own and peer bubbles. The rects come from transcriptActionRect alone,
// so the paint and the hit test cannot drift.
QRectF ChatPainter::transcriptActionRect(const MessageLayout &ml, const QString &action) const
{
    const QRectF bar = ml.transcriptBarRect;
    if (bar.isNull()) return {};
    const auto view = m_transcripts->lookup(talq::transcript::customId(m_model->conversationToken(), ml.messageId));
    if (view.state == VoiceTranscriptService::State::Idle)
        return bar;
    QString label;
    if (action == QLatin1String("cancel")) label = tr("Cancel");
    else if (action == QLatin1String("retry")) label = tr("Retry");
    else if (action == QLatin1String("again")) label = tr("Transcribe again");
    else if (action == QLatin1String("show")) label = tr("Show transcript");
    else if (action == QLatin1String("hide")) label = tr("Hide");
    const QFontMetricsF fm(voiceChipFont());
    const qreal w = fm.horizontalAdvance(label) + 4;
    qreal right = bar.right();
    if (view.state == VoiceTranscriptService::State::Done && action != QLatin1String("again"))
        right -= fm.horizontalAdvance(tr("Transcribe again")) + 4 + kTranscriptActionGap;
    if (view.state == VoiceTranscriptService::State::Done && view.collapsed
        && action == QLatin1String("show"))
        return QRectF(bar.left(), bar.top(), qMax(0.0, right - bar.left()), bar.height());
    return QRectF(right - w, bar.top(), w, bar.height());
}

// The well around a voice message's transcript, as on Android: a rounded box
// with a faint fill and a 1 px edge in the muted ink. The fill alone barely
// differs from the bubble; the edge is what shows the well.
void ChatPainter::paintTranscriptWell(QPainter *p, const QRectF &well) const
{
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    QColor fill = m_theme.isLight ? m_theme.textPrimary : m_theme.bgPrimary;
    fill.setAlphaF(m_theme.isLight ? 0.05f : 0.5f);
    p->setBrush(fill);
    p->setPen(QPen(m_theme.textMuted, 1.0));
    p->drawRoundedRect(well.adjusted(0.5, 0.5, -0.5, -0.5), 8.0, 8.0);
    p->restore();
}

void ChatPainter::paintTranscriptBar(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    if (!transcriptEligible(ml)) return;
    const auto view = m_transcripts->lookup(talq::transcript::customId(m_model->conversationToken(), ml.messageId));
    QRectF bar = ml.transcriptBarRect.translated(0, offsetY);
    // As the Android well's header: semibold, the label in the text ink.
    const QFontMetricsF fm(voiceChipFont());
    p->save();
    p->setFont(voiceChipFont());
    const QColor labelInk = m_theme.textPrimary;
    QString label, action;
    switch (view.state) {
    case VoiceTranscriptService::State::Idle: action = tr("Transcribe"); break;
    case VoiceTranscriptService::State::Working:
        label = tr("Transcribing…"); action = tr("Cancel"); break;
    case VoiceTranscriptService::State::Done:
        label = view.collapsed ? QString() : tr("Transcript");
        action = view.collapsed ? tr("Show transcript") : tr("Hide"); break;
    case VoiceTranscriptService::State::Failed:
        label = view.reason; action = tr("Retry"); break;
    }
    if (view.state == VoiceTranscriptService::State::Done) {
        const QRectF again = transcriptActionRect(ml, QStringLiteral("again")).translated(0, offsetY);
        p->setPen(m_theme.accentText);
        p->drawText(again, Qt::AlignVCenter | Qt::AlignRight, tr("Transcribe again"));
    }
    const QString key = view.state == VoiceTranscriptService::State::Idle ? QStringLiteral("start")
        : view.state == VoiceTranscriptService::State::Working ? QStringLiteral("cancel")
        : view.state == VoiceTranscriptService::State::Failed ? QStringLiteral("retry")
        : view.collapsed ? QStringLiteral("show") : QStringLiteral("hide");
    const QRectF actionRect = transcriptActionRect(ml, key).translated(0, offsetY);
    if (!label.isEmpty()) {
        const QRectF labelRect(bar.left(), bar.top(), qMax(0.0, actionRect.left() - bar.left() - kTranscriptActionGap), bar.height());
        p->setPen(labelInk);
        p->drawText(labelRect, Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(label, Qt::ElideRight, int(labelRect.width())));
    }
    // A whole-line action reads from the left, where the label would be.
    const bool wholeLine = view.state == VoiceTranscriptService::State::Idle
        || (view.state == VoiceTranscriptService::State::Done && view.collapsed);
    p->setPen(m_theme.accentText);
    p->drawText(actionRect, Qt::AlignVCenter | (wholeLine ? Qt::AlignLeft : Qt::AlignRight),
                wholeLine ? fm.elidedText(action, Qt::ElideRight, int(actionRect.width())) : action);
    p->restore();
}

// Link-preview cards: a quiet box under the text -- an accent strip, the site,
// the page's title and description, and a small picture when it has one.
//
// Everything about a card comes from a web page, so it is drawn as PLAIN TEXT
// (never HTML), cut to a fixed number of lines, and a click opens the address the
// sender typed, not anything the page supplied (see LinkPreviewLogic.h).
//
// The ground is the bubble's own: the fill is the text colour at a few percent
// alpha, and the ink is the text colour too, so it derives from the pairing the
// theme conformance test already scores on BOTH bubble kinds instead of
// introducing a token that is only right on one of them (the audio attachment
// does the same).
void ChatPainter::paintLinkCards(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    if (ml.linkCards.isEmpty())
        return;
    const QVector<talq::linkpreview::ReadyCard> ready = m_linkPreviews->readyCards(ml.previewUrls);
    if (ready.isEmpty())
        return;
    const talq::linkpreview::CardFonts fonts = talq::linkpreview::cardFonts(m_theme);

    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    for (const LinkCardSlot &slot : ml.linkCards) {
        const talq::linkpreview::ReadyCard *rc = nullptr;
        for (const auto &r : ready) {
            if (r.data.url == slot.url) { rc = &r; break; }
        }
        // Gone since this layout was made (the service was cleared): the rebuild
        // that follows drops the room, there is just nothing to draw meanwhile.
        if (!rc)
            continue;

        const QRectF card = slot.rect.translated(0, offsetY);
        if (card.bottom() < 0 || card.top() > height())
            continue;
        const talq::linkpreview::CardMeasure cm =
            talq::linkpreview::measureCard(m_theme, *rc, card.width());
        const auto at = [&card](const QRectF &r) { return r.translated(card.topLeft()); };

        // The same faint text-colour wash the reply-quote inset uses (16 on the
        // light theme, 14 on the dark ones), so the site name can take the quote
        // author's ink tokens -- accent text corrected against exactly this ground
        // on each bubble kind and already scored by theme-conformance-test.
        QColor fill = m_theme.textPrimary;
        fill.setAlpha(m_theme.isLight ? 16 : 14);
        p->setPen(Qt::NoPen);
        p->setBrush(fill);
        p->drawRoundedRect(card, 8, 8);

        // The strip is clipped to the card's rounded corners.
        p->save();
        QPainterPath clip;
        clip.addRoundedRect(card, 8, 8);
        p->setClipPath(clip);
        p->fillRect(at(cm.g.bar), m_theme.accentText);
        p->restore();

        // Site
        p->setFont(fonts.site);
        p->setPen(ml.isOwn ? m_theme.quoteInkOwn : m_theme.quoteInkPeer);
        p->drawText(at(cm.g.site), Qt::AlignLeft | Qt::AlignVCenter,
                    QFontMetricsF(fonts.site).elidedText(rc->data.site, Qt::ElideRight,
                                                         cm.g.site.width()));

        // Title, then description: the exact lines the layout counted.
        p->setFont(fonts.title);
        p->setPen(m_theme.textPrimary);
        const qreal titleLineH = QFontMetricsF(fonts.title).lineSpacing();
        for (int i = 0; i < cm.titleLines.size(); ++i) {
            const QRectF lr = at(cm.g.title).adjusted(0, i * titleLineH, 0, 0);
            p->drawText(QRectF(lr.left(), lr.top(), lr.width(), titleLineH),
                        Qt::AlignLeft | Qt::AlignVCenter, cm.titleLines.at(i));
        }
        if (!cm.descLines.isEmpty()) {
            p->setFont(fonts.desc);
            QColor ink = m_theme.textPrimary;
            ink.setAlpha(200);          // theme-conformance-test scores exactly this
            p->setPen(ink);
            const qreal descLineH = QFontMetricsF(fonts.desc).lineSpacing();
            for (int i = 0; i < cm.descLines.size(); ++i) {
                const QRectF lr = at(cm.g.desc).adjusted(0, i * descLineH, 0, 0);
                p->drawText(QRectF(lr.left(), lr.top(), lr.width(), descLineH),
                            Qt::AlignLeft | Qt::AlignVCenter, cm.descLines.at(i));
            }
        }

        // Picture. The box is reserved as soon as the card is, so the card does
        // not change size when the image lands; until then (or if it never
        // does) it is a plain tinted square.
        if (rc->hasThumb) {
            const QRectF tr = at(cm.g.thumb);
            QPainterPath tclip;
            tclip.addRoundedRect(tr, 6, 6);
            p->save();
            p->setClipPath(tclip);
            const QImage th = m_linkPreviews->thumb(slot.url);
            if (!th.isNull()) {
                p->drawImage(tr, th);
            } else {
                QColor ph = m_theme.textPrimary;
                ph.setAlphaF(0.10f);
                p->fillRect(tr, ph);
            }
            p->restore();
        }
    }
    p->restore();
}

// An audio attachment (a voice message or an audio file): a round play/pause
// control, the clip's loudness as bars, the speed, and a line with its length.
// Painted instead of the generic document pill because a voice message
// answered by "📄 voice-message.mp3, 84 KB" tells you nothing you wanted to
// know -- not how long it is, not whether you have heard it, and clicking it
// only handed the file to whatever the OS opens .mp3 with. Same parts as TalQ
// for Android's RichVoiceCard, in this app's calmer style.
//
// State comes from the ONE AudioPlayer: only the clip it currently holds shows
// progress, everything else paints at rest. That is why the player is
// single-slot -- the painter never has to decide between two playing bubbles.

ChatPainter::VoiceCardRects ChatPainter::voiceCardRects(const QRectF &card) const
{
    VoiceCardRects r;
    // The Android card's layout: one row with the play disc, the bars and the
    // speed chip, and under the bars a line with the length.
    const qreal d = 40.0;

    // The line under the bars: one line of the time font.
    const qreal metaH = QFontMetricsF(m_theme.timeFont()).height();
    const qreal waveLeft = card.left() + kAudioButtonZone;
    r.meta = QRectF(waveLeft, card.bottom() - metaH - 3.0, 0, metaH);

    // The chip is as wide as its widest label, so it does not change size as
    // the speed steps.
    const QFontMetricsF cfm(voiceChipFont());
    qreal chipW = 0;
    for (const QString &label : {QStringLiteral("1\u00D7"), QStringLiteral("1.5\u00D7"),
                                 QStringLiteral("2\u00D7")})
        chipW = qMax(chipW, cfm.horizontalAdvance(label));
    chipW = qMax(40.0, chipW + 10.0);
    const qreal chipH = qMax(24.0, cfm.height() + 6.0);

    const qreal waveTop = card.top() + 2.0;
    const qreal waveBottom = qMax(waveTop + 12.0, r.meta.top() - 1.0);
    const qreal waveMid = (waveTop + waveBottom) / 2.0;
    r.button = QRectF(card.left() + 2.0, waveMid - d / 2.0, d, d);
    r.speed = QRectF(card.right() - kAudioRightPad - chipW, waveMid - chipH / 2.0, chipW, chipH);
    const qreal waveRight = qMax(waveLeft + 8.0, r.speed.left() - 8.0);
    r.wave = QRectF(waveLeft, waveTop, waveRight - waveLeft, waveBottom - waveTop);
    r.meta.setRight(card.right() - kAudioRightPad);
    return r;
}

QFont ChatPainter::voiceChipFont() const
{
    QFont f = m_theme.timeFont();
    f.setWeight(QFont::DemiBold);
    return f;
}

double ChatPainter::waveFraction(const VoiceCardRects &r, qreal x)
{
    return r.wave.width() > 1.0 ? qBound(0.0, (x - r.wave.left()) / r.wave.width(), 1.0) : 0.0;
}

bool ChatPainter::voiceUnplayed(const MessageLayout &ml) const
{
    return ml.isVoiceMessage && !ml.isOwn && !ml.isSystem
        && m_played.unplayed(ml.messageId, ml.timestamp);
}

void ChatPainter::voiceCardAction(int messageId, int fileId, const QString &fileName,
                                  double fraction, bool onTrack)
{
    if (fileId <= 0)
        return;
    // The user played or sought it: its bars may now be fetched whatever its
    // size (up to the played limit), and it is marked heard once it plays.
    for (const MessageLayout &ml : std::as_const(m_layouts)) {
        if (ml.messageId != messageId || ml.fileId != fileId)
            continue;
        m_waveforms->request({ml.fileId, ml.fileEtag, ml.fileName, ml.fileSize}, ml.isVoiceMessage);
        if (voiceUnplayed(ml)) {
            m_playIntentMessage = messageId;
            m_playIntentFile = fileId;
        }
        break;
    }
    emit audioClicked(fileId, fileName, fraction, onTrack);
}

void ChatPainter::paintAudioAttachment(QPainter *p, const MessageLayout &ml,
                                       const QRectF &fr)
{
    const bool active  = m_audio && m_audio->currentFileId() == ml.fileId;
    const bool playing = active && m_audio->isPlaying();
    const bool dragging = m_voiceDrag.valid() && m_voiceDrag.messageId == ml.messageId
        && m_voiceDrag.fileId == ml.fileId;
    const double frac  = dragging ? m_voiceDrag.fraction
                                  : (active ? m_audio->progress() : 0.0);
    const bool unplayed = voiceUnplayed(ml) && !active;
    const VoiceCardRects r = voiceCardRects(fr);

    // The bars: asked for while the card is on screen (observe() only queues).
    const VoiceWaveform::Shape shape = m_waveforms->shape(ml.fileId, ml.fileEtag);
    if (!shape.isValid())
        m_waveforms->observe({ml.fileId, ml.fileEtag, ml.fileName, ml.fileSize});

    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);

    // NO pill behind this. The bubble is already the container, and the first
    // cut drew a filled surface pill inside it with a fully saturated accent
    // disc on top -- a container inside a container, and on an own-message
    // bubble (which is itself accent-tinted) that put accent on accent. The
    // bubble carries the ground; this draws only what means something.
    // One ink for both bubble kinds: textPrimary is the scored pairing on
    // each of them, so the bars and the text derive from it by alpha rather
    // than from a token that is only correct on one ground.
    const QColor ink = m_theme.textPrimary;
    QColor muted = ink; muted.setAlphaF(0.72f);

    // ── Play / pause control ──
    // As the Android card: a filled disc while the message waits to be heard or
    // plays, its glyph in the ink that reads on that fill; once heard, only a
    // thin ring on the bubble's own ground, so old messages carry no colour.
    const QRectF btn = r.button;
    const qreal d = btn.width();
    const bool filled = unplayed || playing;
    const QColor fill = m_theme.unreadBadge;
    const QColor glyph = filled ? m_theme.inkOn(fill) : m_theme.textPrimary;
    if (filled) {
        p->setPen(Qt::NoPen);
        p->setBrush(fill);
        p->drawEllipse(btn);
    } else {
        p->setBrush(Qt::NoBrush);
        p->setPen(QPen(m_theme.textSecondary, 1.0));
        p->drawEllipse(btn.adjusted(0.5, 0.5, -0.5, -0.5));
    }

    p->setPen(Qt::NoPen);
    p->setBrush(glyph);
    const qreal g = d * 0.22;                       // glyph half-extent
    const QPointF c = btn.center();
    if (playing) {
        // Two bars, drawn rather than glyphs: ⏸/▶ vary wildly by font and
        // render muddy at this size, and the pair needs an exact optical
        // centre that a text baseline will not give.
        const qreal bw = g * 0.42, gap = g * 0.30;
        p->drawRoundedRect(QRectF(c.x() - gap - bw, c.y() - g, bw, g * 2), 1.2, 1.2);
        p->drawRoundedRect(QRectF(c.x() + gap,      c.y() - g, bw, g * 2), 1.2, 1.2);
    } else {
        // Nudged right by a fifth of its width: a triangle centred on its
        // bounding box reads as left-heavy inside a circle.
        QPainterPath tri;
        const qreal nudge = g * 0.20;
        tri.moveTo(c.x() - g * 0.62 + nudge, c.y() - g * 0.86);
        tri.lineTo(c.x() + g * 0.92 + nudge, c.y());
        tri.lineTo(c.x() - g * 0.62 + nudge, c.y() + g * 0.86);
        tri.closeSubpath();
        p->fillPath(tri, glyph);
    }

    // ── Waveform ──
    // As the Android card: 30 bars, the played part in the text ink and the
    // rest muted; while the clip's shape is not known, a dotted line, never
    // bars that would pass for a waveform.
    const QRectF wave = r.wave;
    if (wave.width() > 16.0) {
        const int count = 30;
        const qreal step = wave.width() / count;
        const QColor playedInk = m_theme.textPrimary;
        const QColor futureInk = m_theme.textMuted;
        p->setPen(Qt::NoPen);
        for (int i = 0; i < count; ++i) {
            p->setBrush(i < frac * count ? playedInk : futureInk);
            if (!shape.isValid()) {
                p->drawEllipse(QPointF(wave.left() + i * step + step * 0.28, wave.center().y()), 1.2, 1.2);
                continue;
            }
            const int src = qMin(int(shape.bars.size()) - 1, i * VoiceWaveform::kBars / count);
            const qreal amp = src >= 0 ? qBound(0.0, qreal(shape.bars.at(src)), 1.0) : 0.0;
            const qreal h = wave.height() * (0.18 + 0.55 * amp);
            const qreal barW = step * 0.56;
            p->drawRoundedRect(QRectF(wave.left() + i * step, wave.center().y() - h / 2.0, barW, h),
                               barW / 2.0, barW / 2.0);
        }
        // The exact position while it plays or is dragged.
        if (playing || dragging) {
            const qreal x = wave.left() + wave.width() * frac;
            p->setPen(QPen(playedInk, 1.0));
            p->drawLine(QPointF(x, wave.top() + 5.0), QPointF(x, wave.bottom() - 5.0));
        }
    }

    // ── Speed chip ──
    {
        const double rate = m_audio ? m_audio->rate() : 1.0;
        // QString::number is locale-free: "1.5", never "1,5".
        const QString label = QString::number(rate) + QChar(0x00D7);
        QColor chipFill = ink;
        chipFill.setAlphaF(0.08f);   // the Android chip's wash
        p->setPen(Qt::NoPen);
        p->setBrush(chipFill);
        p->drawRoundedRect(r.speed, 8.0, 8.0);
        p->setFont(voiceChipFont());
        p->setPen(ink);
        p->drawText(r.speed, Qt::AlignCenter, label);
    }

    // ── Length, name, unheard dot ──
    {
        const QFont tf = m_theme.timeFont();
        const QFontMetricsF tfm(tf);
        p->setFont(tf);
        const QRectF meta = r.meta;
        qreal x = meta.left();
        const qint64 duration = (active && m_audio->durationMs() > 0) ? m_audio->durationMs()
                                                                     : shape.durationMs;
        const auto drawPart = [&](const QString &text, const QColor &color) {
            if (text.isEmpty() || x >= meta.right())
                return;
            const QString shown = tfm.elidedText(text, Qt::ElideRight, meta.right() - x);
            p->setPen(color);
            p->drawText(QRectF(x, meta.top(), meta.right() - x, meta.height()),
                        Qt::AlignLeft | Qt::AlignVCenter, shown);
            x += tfm.horizontalAdvance(shown);
        };
        if (duration <= 0) {
            // Not known yet: what it is and, when the server said, its size.
            QString what = ml.isVoiceMessage ? tr("Voice message") : tr("Audio");
            if (ml.fileSize > 0) {
                const qint64 s = ml.fileSize;
                const QString size = s < 1024 ? QString::number(s) + QStringLiteral(" B")
                    : s < 1024 * 1024 ? QString::number(s / 1024) + QStringLiteral(" KB")
                    : QString::number(s / (1024.0 * 1024.0), 'f', 1) + QStringLiteral(" MB");
                what += QStringLiteral(" \u00B7 ") + size;
            }
            drawPart(what, muted);
        } else if (active && (playing || m_audio->positionMs() > 0)) {
            drawPart(formatClock(m_audio->positionMs()), ink);
            drawPart(QStringLiteral(" / ") + formatClock(duration), muted);
        } else {
            drawPart(formatClock(duration), ink);
        }
        // Waiting to be heard: a small accent disc beside the length (the
        // Android card's countFill, which is accentText there too).
        if (unplayed && x + 14.0 <= meta.right()) {
            const qreal dotD = 8.0;
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.unreadBadge);   // the play disc's fill, as on Android
            p->drawEllipse(QRectF(x + 6.0, meta.center().y() - dotD / 2.0, dotD, dotD));
            x += 6.0 + dotD;
        }
        // An audio file (not a recording): its name, which says what it is.
        if (!ml.isVoiceMessage && !ml.fileName.isEmpty())
            drawPart(QStringLiteral("  \u00B7  ") + ml.fileName, muted);
    }
    p->restore();
}

// The play mark of a video: a dark disc with a near-white triangle, the scrim
// and ink of the time over a photo (paintImageTimeOverlay), legible over any
// picture in any theme. Centred on `over`, sized from it.
void ChatPainter::paintPlayMark(QPainter *p, const QRectF &over)
{
    const qreal d = qBound(20.0, qMin(over.width(), over.height()) * 0.35, 44.0);
    const QRectF disc(over.center().x() - d / 2.0, over.center().y() - d / 2.0, d, d);
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    p->setPen(Qt::NoPen);
    p->setBrush(QColor(0, 0, 0, 150));
    p->drawEllipse(disc);
    const qreal s = d * 0.36;
    const QPointF c = disc.center() + QPointF(s * 0.15, 0);   // a play triangle looks centred a little right
    QPainterPath tri;
    tri.moveTo(c.x() - s * 0.5, c.y() - s * 0.6);
    tri.lineTo(c.x() + s * 0.6, c.y());
    tri.lineTo(c.x() - s * 0.5, c.y() + s * 0.6);
    tri.closeSubpath();
    p->setBrush(QColor(248, 248, 248));
    p->drawPath(tri);
    p->restore();
}

QString ChatPainter::formatClock(qint64 ms) { return talq::formatClock(ms); }

// ─── A card something is laid over (a playing video) ─

QRectF ChatPainter::videoCardRect(int messageId, int fileId, qreal *radius) const
{
    for (const MessageLayout &ml : m_layouts) {
        if (ml.messageId != messageId || ml.fileId != fileId)
            continue;
        // Only the picture card: an album's tile is too small to watch, a pill no picture.
        if (ml.albumIndex >= 0 || !ml.fileHasPreview || ml.fileRect.isEmpty())
            return {};
        if (radius)
            *radius = ml.imageBubble ? PainterTheme::radiusNormal : PainterTheme::radiusSmall;
        return ml.fileRect.translated(0, -m_scrollY);
    }
    return {};
}

QRectF ChatPainter::jumpButtonRect() const
{
    const talq::JumpToBottomLayout jl = jumpToBottomLayout();
    if (!jl.visible) return {};
    return QRectF(jl.button.x, jl.button.y, jl.button.w, jl.button.h).adjusted(-4, -4, 4, 4);
}

void ChatPainter::trackCard(int messageId, int fileId)
{
    m_trackedMessage = messageId;
    m_trackedFile = fileId;
    m_trackedRect = messageId ? videoCardRect(messageId, fileId) : QRectF();
}

// The rows move by scrolling and by every re-layout. Scrolling says so at once, so what lies
// over the card moves with it; a re-layout ends in a paint, which says it after the paint (a
// widget must not be moved from inside one).
void ChatPainter::reportTrackedCard()
{
    if (m_trackedMessage == 0)
        return;
    const QRectF rect = videoCardRect(m_trackedMessage, m_trackedFile);
    if (rect == m_trackedRect)
        return;
    m_trackedRect = rect;
    emit trackedCardMoved();
}

void ChatPainter::paintFileAttachment(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    QRectF fr = ml.fileRect.translated(0, offsetY);
    bool isImage = ml.fileMime.startsWith(QLatin1String("image/"));
    // A lone video the server makes a preview of: drawn as that picture with
    // the album tile's play mark (LayoutEngine sized it like a picture). A
    // click plays it there (MainWindow::playVideo). Without a preview: the file pill.
    const bool videoPoster = ml.fileHasPreview && ml.fileMime.startsWith(QLatin1String("video/"));

    if (ml.albumIndex >= 0) {
        paintAlbumTile(p, ml, fr);
        return;
    }

    if (ml.fileMime.startsWith(QLatin1String("audio/"))) {
        // The transcript's well first: the transcript text is painted over it.
        if (!ml.transcriptWellRect.isNull())
            paintTranscriptWell(p, ml.transcriptWellRect.translated(0, fr.top() - ml.fileRect.top()));
        paintAudioAttachment(p, ml, fr);
        return;
    }

    if (isImage || videoPoster) {
        // Try to draw the loaded preview image
        QImage preview = fetchFilePreview(ml.fileId);
        QRectF shown = fr;   // where the picture ended up (the play mark goes on it)
        const qreal radius = ml.imageBubble ? PainterTheme::radiusNormal
                                            : PainterTheme::radiusSmall;
        if (!preview.isNull()) {
            if (ml.imageBubble) {
                // Flush fill: fileRect is already aspect-tight, so fill it
                // exactly and round all four corners to the bubble radius.
                QImage scaled = preview.scaled(
                    qRound(fr.width()), qRound(fr.height()),
                    Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                p->save();
                QPainterPath clip;
                clip.addRoundedRect(fr, radius, radius);
                p->setClipPath(clip);
                p->drawImage(fr.topLeft(), scaled);
                p->restore();
            } else {
                // Scale to fit within the rect while keeping aspect ratio
                QImage scaled = preview.scaled(
                    qRound(fr.width()), qRound(fr.height()),
                    Qt::KeepAspectRatio, Qt::SmoothTransformation);
                // Center horizontally within the file rect
                qreal imgX = fr.left() + (fr.width() - scaled.width()) / 2.0;
                // Draw with rounded corners
                p->save();
                QPainterPath clip;
                clip.addRoundedRect(QRectF(imgX, fr.top(), scaled.width(), scaled.height()),
                                    radius, radius);
                p->setClipPath(clip);
                p->drawImage(QPointF(imgX, fr.top()), scaled);
                p->restore();
                shown = QRectF(imgX, fr.top(), scaled.width(), scaled.height());
            }
        } else {
            // Placeholder: surface rect with filename (a video: its play mark
            // alone, as an album's video tile).
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.bgSurface);
            p->drawRoundedRect(fr, radius, radius);

            if (!videoPoster) {
                p->setPen(m_theme.textSecondary);
                p->setFont(m_theme.timeFont());
                p->drawText(fr, Qt::AlignCenter, ml.fileName);
            }
        }
        if (videoPoster)
            paintPlayMark(p, shown);
    } else {
        // Non-image file: draw a pill with document icon + filename
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.bgSurface);
        p->drawRoundedRect(fr, fr.height() / 2.0, fr.height() / 2.0);

        // Document icon (Unicode page symbol)
        QFont iconFont = m_theme.bodyFont();
        iconFont.setPixelSize(18);
        QRectF iconR(fr.left() + 12, fr.top(), 24, fr.height());
        p->setPen(m_theme.accentText);
        p->setFont(iconFont);
        p->drawText(iconR, Qt::AlignCenter, QStringLiteral("\U0001F4C4"));

        // Filename + size
        QRectF textR(iconR.right() + 4, fr.top(), fr.width() - 52, fr.height());
        QString sizeStr;
        if (ml.fileSize > 0) {
            if (ml.fileSize < 1024) sizeStr = QString::number(ml.fileSize) + " B";
            else if (ml.fileSize < 1024 * 1024) sizeStr = QString::number(ml.fileSize / 1024) + " KB";
            else sizeStr = QString::number(ml.fileSize / (1024.0 * 1024.0), 'f', 1) + " MB";
        }

        if (sizeStr.isEmpty()) {
            // Just filename
            p->setPen(m_theme.textPrimary);
            p->setFont(m_theme.bodyFont());
            QFontMetrics fm(m_theme.bodyFont());
            p->drawText(textR, Qt::AlignLeft | Qt::AlignVCenter,
                         fm.elidedText(ml.fileName, Qt::ElideMiddle, qRound(textR.width())));
        } else {
            // Filename on top, size below
            qreal halfH = textR.height() / 2.0;
            QRectF nameR(textR.left(), textR.top(), textR.width(), halfH);
            QRectF sizeR(textR.left(), textR.top() + halfH, textR.width(), halfH);

            p->setPen(m_theme.textPrimary);
            p->setFont(m_theme.bodyFont());
            QFontMetrics fm(m_theme.bodyFont());
            p->drawText(nameR, Qt::AlignLeft | Qt::AlignBottom,
                         fm.elidedText(ml.fileName, Qt::ElideMiddle, qRound(nameR.width())));

            p->setPen(m_theme.textMuted);
            p->setFont(m_theme.timeFont());
            p->drawText(sizeR, Qt::AlignLeft | Qt::AlignTop, sizeStr);
        }
    }
}

// ─── Albums (core/AlbumLogic.h) ─────────────────────

// The round selection mark (selection mode): ticked when selected.
void ChatPainter::paintSelectionCheck(QPainter *p, const QRectF &r, bool selected)
{
    if (selected) {
        // Filled teal circle with ink checkmark (No-Gray: not #fff)
        p->setPen(QPen(m_theme.controlInk, 2));
        p->setBrush(m_theme.accent);
        p->drawEllipse(r);
        const QPointF c = r.center();
        const qreal s = r.width() / 24.0;   // the tick was drawn for a 24 px circle
        p->drawLine(QPointF(c.x() - 5 * s, c.y()), QPointF(c.x() - 1 * s, c.y() + 4 * s));
        p->drawLine(QPointF(c.x() - 1 * s, c.y() + 4 * s), QPointF(c.x() + 5 * s, c.y() - 4 * s));
    } else {
        // Warm unselected circle (No-Gray: warm tokens, not cold gray)
        p->setPen(QPen(m_theme.textMuted, 2));
        p->setBrush(m_theme.bgSurface);
        p->drawEllipse(r);
    }
}

// The bubble behind an album that has a caption or reaction pills to sit on, in
// the colours of a single message's bubble. A block of photos alone has none.
void ChatPainter::paintAlbumFrame(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    if (!ml.albumFramed || ml.albumRect.isNull())
        return;
    const QRectF r = ml.albumRect.translated(0, offsetY);
    p->setPen(Qt::NoPen);
    p->setBrush(ml.isOwn ? m_theme.bgMessageOwn : m_theme.bgSurface);   // Ladder Rule, as the bubbles
    p->drawRoundedRect(r, PainterTheme::radiusNormal, PainterTheme::radiusNormal);
}

// One photo of an album, cropped to fill its tile (never stretched). A video shows
// the server's preview when the server makes one, else a plain tile, with a play
// mark either way; a click on it plays it in a window of its own.
void ChatPainter::paintAlbumTile(QPainter *p, const MessageLayout &ml, const QRectF &fr)
{
    const bool isVideo = ml.fileMime.startsWith(QLatin1String("video/"));
    const QSize target(qMax(1, qRound(fr.width())), qMax(1, qRound(fr.height())));
    // Only a tile on screen (or about to be) asks for its preview. The paint loop
    // keeps a whole album once any of it shows, and every preview is a full-size
    // download held in a 50 MB cache: asking for the tiles nobody can see pushed
    // the visible ones out, and they were asked for again, round and round.
    constexpr qreal kTileFetchMargin = 120;
    const bool nearView = fr.bottom() >= -kTileFetchMargin
        && fr.top() <= height() + kTileFetchMargin;
    QImage preview;
    QImage kept;   // the tile already cut, when the full preview is no longer cached
    if (!(isVideo && !ml.fileHasPreview)) {
        const auto cachedIt = m_previewCache.constFind(ml.fileId);
        const auto keptIt = m_tileImages.find(ml.fileId);
        if (cachedIt != m_previewCache.constEnd()) {
            preview = cachedIt.value();
        } else if (keptIt != m_tileImages.end() && keptIt->size == target
                   && !keptIt->image.isNull()) {
            kept = keptIt->image;   // evicted, but the tile is all we draw: no new download
            keptIt->used = ++m_tileUse;
        } else if (nearView) {
            preview = fetchFilePreview(ml.fileId);
        }
    }
    const qreal radius = PainterTheme::radiusSmall;

    p->save();
    QPainterPath clip;
    clip.addRoundedRect(fr, radius, radius);
    p->setClipPath(clip);
    if (!kept.isNull()) {
        p->drawImage(fr, kept);
    } else if (!preview.isNull()) {
        // Scaled and cropped to the tile once and kept, not on every paint: an
        // album puts up to ten photos on screen, and a scroll repaints them all.
        // Only what is painted is kept: a panorama scaled to cover its tile is
        // many times the tile's size.
        // Bounded by dropping the copy drawn longest ago, never by wiping them
        // all: a visible tile whose preview was evicted has only its copy, and
        // a wipe sent every such tile back to its name and a new download.
        if (m_tileImages.size() >= 64 && !m_tileImages.contains(ml.fileId)) {
            auto oldest = m_tileImages.begin();
            for (auto it = m_tileImages.begin(); it != m_tileImages.end(); ++it) {
                if (it->used < oldest->used)
                    oldest = it;
            }
            m_tileImages.erase(oldest);
        }
        TileImage &cached = m_tileImages[ml.fileId];
        cached.used = ++m_tileUse;
        if (cached.source != preview.cacheKey() || cached.size != target) {
            cached.source = preview.cacheKey();
            cached.size = target;
            const QImage cover = preview.scaled(target, Qt::KeepAspectRatioByExpanding,
                                                Qt::SmoothTransformation);
            cached.image = cover.copy((cover.width() - target.width()) / 2,
                                      (cover.height() - target.height()) / 2,
                                      target.width(), target.height());
        }
        p->drawImage(fr, cached.image);
    } else {
        // Placeholder until the preview arrives (or for good, when there is none).
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.bgSurface);
        p->drawRect(fr);
        if (!isVideo) {
            const QFontMetrics fm(m_theme.timeFont());
            p->setPen(m_theme.textSecondary);
            p->setFont(m_theme.timeFont());
            p->drawText(fr.adjusted(6, 0, -6, 0), Qt::AlignCenter,
                        fm.elidedText(ml.fileName, Qt::ElideMiddle, qMax(0, qRound(fr.width()) - 12)));
        }
    }
    p->restore();

    if (isVideo)
        paintPlayMark(p, fr);
}

// What marks ONE photo of an album: the highlight of a jump to it (a quote
// clicked, a search hit) and, in selection mode, its own tint and tick. A single
// message marks its whole bubble or row; here that would mark every photo.
void ChatPainter::paintAlbumTileMarks(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    const QRectF tile = ml.fileRect.translated(0, offsetY);
    if (tile.isEmpty())
        return;
    const qreal radius = PainterTheme::radiusSmall;
    const bool jumpedTo = ml.messageId == m_highlightMessageId && m_highlightTimer
        && m_highlightTimer->isActive();
    const bool selected = m_selectionMode && m_selectedIds.contains(ml.messageId);
    if (jumpedTo || selected) {
        p->setPen(jumpedTo ? QPen(m_theme.accent, 2) : QPen(Qt::NoPen));
        p->setBrush(QColor(m_theme.accent.red(), m_theme.accent.green(), m_theme.accent.blue(),
                           selected ? 90 : 60));
        p->drawRoundedRect(tile.adjusted(1, 1, -1, -1), radius, radius);
    }
    if (m_selectionMode && !ml.isSystem) {
        const qreal ck = qMin(22.0, qMin(tile.width(), tile.height()) - 8.0);
        if (ck >= 12.0)
            paintSelectionCheck(p, QRectF(tile.left() + 6, tile.top() + 6, ck, ck), selected);
    }
}

// ─── Reactions ──────────────────────────────────────

void ChatPainter::paintReactions(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    QRectF bar = ml.reactBarRect.translated(0, offsetY);

    // Parse: "emoji1 count1  emoji2 count2" (double-space separated tokens)
    QStringList tokens = ml.reactions.split(QStringLiteral("  "), Qt::SkipEmptyParts);

    // Must match hitTestReaction exactly — same fonts, same padding, same
    // overflow rule. That is why both the arithmetic (ReactionLayout.h) and
    // its inputs (reactionLayoutParams/reactionFonts, defined once beside
    // hitTestReaction) are shared rather than re-literaled here.
    const ReactionFonts fonts = reactionFonts();
    QFont emojiFont = fonts.emoji;
    QFont countFont = fonts.count;

    QFontMetrics fmEmoji(emojiFont);
    QFontMetrics fmCount(countFont);

    const qreal pillH = bar.height();

    QColor pillBg = m_theme.textPrimary;         // warm-tinted, No-Gray
    pillBg.setAlpha(16);
    QColor countColor = m_theme.textSecondary;

    // Measure every pill first, then lay them out through the shared
    // geometry so hit-testing sees exactly these rects.
    struct TokenParts { QString emoji, count; };
    QList<TokenParts> parts;
    std::vector<talq::ReactionMetrics> metrics;
    for (const QString &token : tokens) {
        // Each token is "emoji count" (single space)
        int lastSpace = token.lastIndexOf(' ');
        if (lastSpace <= 0) continue;
        TokenParts tp{ token.left(lastSpace), token.mid(lastSpace + 1) };
        parts << tp;
        metrics.push_back({ fmEmoji.horizontalAdvance(tp.emoji),
                            fmCount.horizontalAdvance(tp.count) });
    }

    const talq::ReactionLayoutParams lp = reactionLayoutParams(bar);
    const qreal pillPadX = lp.padX;
    const auto rects = talq::layoutReactionPills(metrics, lp);

    for (int i = 0; i < parts.size(); ++i) {
        if (!rects[i].visible) break;

        const QString &emoji = parts[i].emoji;
        const QString &count = parts[i].count;
        const int emojiW = metrics[i].emojiWidth;
        const int countW = metrics[i].countWidth;
        const qreal x = rects[i].x;
        const qreal pillW = rects[i].width;

        QRectF pill(x, bar.top(), pillW, pillH);

        // Your own reactions read differently from everyone else's.
        //
        // Until 0.65.3 TalQ did not parse `reactionsSelf` at all, so every pill
        // looked identical and there was no way to tell "three people liked
        // this" from "three people including me" -- nor, before clicking,
        // whether a click would add your reaction or take it away.
        //
        // Marked with the accent tint rather than a border so the bar keeps its
        // shape and nothing shifts by a pixel between the two states; the ink
        // is scored against whichever fill is actually used.
        const bool mine = ml.reactionsSelf.contains(emoji);
        QColor thisPillBg = pillBg;
        QColor thisCountColor = countColor;
        if (mine) {
            thisPillBg = m_theme.accentSoft;
            thisCountColor = m_theme.accentSoftInk;
        }

        // Pill background
        p->setPen(Qt::NoPen);
        p->setBrush(thisPillBg);
        p->drawRoundedRect(pill, pillH / 2.0, pillH / 2.0);

        // Emoji
        QPixmap emojiPix = EmojiData::pixmapFor(emoji, 18);
        if (!emojiPix.isNull()) {
            qreal px = x + pillPadX + (emojiW - emojiPix.width()) / 2.0;
            qreal py = bar.top() + (pillH - emojiPix.height()) / 2.0;
            p->drawPixmap(QPointF(px, py), emojiPix);
        } else {
            p->setPen(m_theme.textPrimary);
            p->setFont(emojiFont);
            p->drawText(QRectF(x + pillPadX, bar.top(), emojiW, pillH),
                         Qt::AlignCenter, emoji);
        }

        // Count
        p->setPen(thisCountColor);
        p->setFont(countFont);
        p->drawText(QRectF(x + pillPadX + emojiW + lp.emojiCountGap, bar.top(), countW, pillH),
                     Qt::AlignCenter, count);
    }
}

// ─── Hover bar geometry ─────────────────────────────

QRectF ChatPainter::hoverBarReactRect(const MessageLayout &ml) const
{
    const qreal btnSize = 28;
    const qreal gap = 8;

    // A photo of an album: the buttons sit inside its own tile, top right. Beside
    // the block they would be shared by every photo of a row, and the pointer on
    // its way to them would cross (and so hover) another photo.
    if (ml.albumIndex >= 0 && !ml.fileRect.isNull()) {
        const int buttons = ml.isOwn ? 1 : 2;
        const qreal x = qMax(ml.fileRect.left() + 2,
                             ml.fileRect.right() - 6 - buttons * btnSize - (buttons - 1) * 4);
        return QRectF(x, ml.fileRect.top() + 6, btnSize, btnSize);
    }

    // Right of bubble
    qreal x = ml.contentRight + gap;
    // For an edge-to-edge image bubble there is no bodyRect; centre the hover
    // buttons on the image itself (bubbleRect), not the whole message block —
    // which includes the author-name/avatar gap above a portrait photo.
    qreal refTop, refBottom;
    if (ml.imageBubble && !ml.bubbleRect.isNull()) {
        refTop    = ml.bubbleRect.top();
        refBottom = ml.bubbleRect.bottom();
    } else if (!ml.stickerRect.isNull()) {
        refTop    = ml.stickerRect.top();
        refBottom = ml.stickerRect.bottom();
    } else if (!ml.bodyRect.isNull()) {
        refTop    = ml.bodyRect.top();
        refBottom = ml.bodyRect.bottom();
    } else {
        refTop    = ml.totalY;
        refBottom = ml.totalY + ml.totalHeight;
    }
    qreal y = refTop + (refBottom - refTop - btnSize) / 2.0;
    y = qBound(ml.totalY, y, ml.totalY + ml.totalHeight - btnSize);
    return QRectF(x, y, btnSize, btnSize);
}

QRectF ChatPainter::hoverBarReplyRect(const MessageLayout &ml) const
{
    const qreal btnSize = 28;
    if (ml.isOwn) {
        // Own messages: reply is the only button, goes at first position
        return hoverBarReactRect(ml);
    }
    // Others: reply goes after react button
    QRectF reactR = hoverBarReactRect(ml);
    return QRectF(reactR.right() + 4, reactR.top(), btnSize, btnSize);
}

// ─── Hover bar painting ─────────────────────────────

void ChatPainter::paintHoverBar(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    const qreal btnSize = 28;
    QRectF replyR = hoverBarReplyRect(ml).translated(0, offsetY);

    auto drawButton = [&](const QRectF &r) {
        p->setPen(QPen(m_theme.divider, 0.5));
        p->setBrush(m_theme.bgSurface);
        p->drawEllipse(r);
    };

    // --- React button (smiley) — only for other people's messages ---
    if (!ml.isOwn) {
    QRectF reactR = hoverBarReactRect(ml).translated(0, offsetY);
    drawButton(reactR);
    {
        qreal cx = reactR.center().x();
        qreal cy = reactR.center().y();
        qreal scale = btnSize / 30.0;  // icons designed for 30px, we use 28

        QPen iconPen(m_theme.textSecondary, 1.8 * scale, Qt::SolidLine, Qt::RoundCap);
        p->setPen(iconPen);
        p->setBrush(Qt::NoBrush);

        // Face circle
        p->drawEllipse(QPointF(cx, cy), 8.0 * scale, 8.0 * scale);

        // Eyes (filled dots)
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.textSecondary);
        p->drawEllipse(QPointF(cx - 3.0 * scale, cy - 2.0 * scale), 1.2 * scale, 1.2 * scale);
        p->drawEllipse(QPointF(cx + 3.0 * scale, cy - 2.0 * scale), 1.2 * scale, 1.2 * scale);

        // Smile arc
        p->setPen(iconPen);
        p->setBrush(Qt::NoBrush);
        QPainterPath smile;
        QRectF smileRect(cx - 4.5 * scale, cy - 0.5 * scale, 9.0 * scale, 7.0 * scale);
        smile.arcMoveTo(smileRect, -160);
        smile.arcTo(smileRect, -160, -220);
        p->drawPath(smile);
    }
    } // end if (!ml.isOwn) for react button

    // --- Reply button (curved arrow) ---
    drawButton(replyR);
    {
        qreal cx = replyR.center().x();
        qreal cy = replyR.center().y();
        qreal scale = btnSize / 30.0;

        QPen iconPen(m_theme.textSecondary, 2.0 * scale, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p->setPen(iconPen);
        p->setBrush(Qt::NoBrush);

        // Arrow pointing left
        QPainterPath arrow;
        arrow.moveTo(cx - 2.0 * scale, cy - 4.0 * scale);
        arrow.lineTo(cx - 7.0 * scale, cy);
        arrow.lineTo(cx - 2.0 * scale, cy + 4.0 * scale);
        p->drawPath(arrow);

        // Curved line from arrow tip to right
        QPainterPath curve;
        curve.moveTo(cx - 7.0 * scale, cy);
        curve.lineTo(cx + 2.0 * scale, cy);
        curve.quadTo(cx + 7.0 * scale, cy, cx + 7.0 * scale, cy + 5.0 * scale);
        p->drawPath(curve);
    }
}

// ─── Avatar image loading ───────────────────────────

// Avatar cache freshness. There is no HTTP cache in TalQ, so the server always
// returns the CURRENT avatar — the in-memory cache is the only staleness
// source. Re-fetch a cached avatar once it is due so a changed avatar appears
// without restarting; a failed (null) fetch retries on a much shorter backoff
// instead of staying blank until restart. The rules (the TTLs, the download's
// timeout, when an "in flight" marker stops being believed, what a failed refresh
// may do to a picture we hold) live in core/AvatarFetchPolicy.h, shared with the
// sidebar and the header so the three cannot drift apart.
QImage ChatPainter::fetchAvatar(const QString &userId)
{
    auto it = m_avatarCache.find(userId);
    if (it != m_avatarCache.end()) {
        if (talq::avatarfetch::due(it.value().isNull(), m_avatarFetchedMs.value(userId, 0),
                                   QDateTime::currentMSecsSinceEpoch()))
            requestAvatar(userId);   // refresh in background; keep showing this one
        return it.value();
    }

    // Start async fetch if not already pending
    requestAvatar(userId);
    return QImage(); // empty = use fallback
}

void ChatPainter::requestAvatar(const QString &userId)
{
    const qint64 started = QDateTime::currentMSecsSinceEpoch();
    // A download in flight is not doubled, but the marker is believed for a minute
    // only: one that never finishes must not block every later refresh.
    const auto pending = m_avatarPending.constFind(userId);
    if (!talq::avatarfetch::mayStart(pending != m_avatarPending.constEnd(),
                                     pending != m_avatarPending.constEnd() ? pending.value() : 0,
                                     started))
        return;
    if (!m_model || !m_model->api() || !m_model->api()->isAuthenticated())
        return;

    m_avatarPending.insert(userId, started);

    ApiClient *api = m_model->api();
    // With a transfer timeout: a stalled download errors out instead of hanging.
    QNetworkReply *reply = api->getAbsoluteUrl(
        QStringLiteral("/index.php/avatar/") + userId + QStringLiteral("/64"),
        talq::avatarfetch::kTransferTimeoutMs);

    connect(reply, &QNetworkReply::finished, this, [this, reply, userId, started]() {
        reply->deleteLater();
        // Only the download that owns the marker releases it.
        // One without a marker, or with a newer one's, is of no use any more (forgetAccount).
        if (m_avatarPending.value(userId, -1) != started)
            return;
        m_avatarPending.remove(userId);
        const qint64 done = QDateTime::currentMSecsSinceEpoch();

        // A failed refresh never blanks a picture we already hold; it is asked for
        // again soon. With nothing to keep, an empty image marks the failure and the
        // short error TTL lets it retry rather than staying blank until restart.
        const auto failed = [this, userId, done]() {
            const auto held = m_avatarCache.constFind(userId);
            const bool hadImage = held != m_avatarCache.constEnd() && !held.value().isNull();
            m_avatarFetchedMs[userId] = talq::avatarfetch::failedStampMs(hadImage, done);
            if (!hadImage)
                m_avatarCache[userId] = QImage();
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

        m_avatarFetchedMs[userId] = done;
        m_avatarCache[userId] = PainterTheme::cropToCircle(img, PainterTheme::avatarSize);
        update(); // repaint with the loaded avatar
    });
}

// ─── File preview image loading ─────────────────────

// Node-count cap, independent of the byte budget in evictPreviewCache(). A
// permanently-broken fileId leaves a 0-byte QImage() "tombstone" entry in
// m_previewCache (see the give-up and decode-failure branches below) so that
// fetchFilePreview() stops re-requesting it. Tombstones contribute nothing to
// the byte total, so the byte-budget eviction alone can never reclaim them —
// this cap is what actually bounds how many entries (live previews +
// tombstones combined) m_previewCache can hold.
static constexpr int kPreviewCacheMaxEntries = 1000;

QImage ChatPainter::fetchFilePreview(int fileId)
{
    auto it = m_previewCache.find(fileId);
    if (it != m_previewCache.end())
        return it.value();

    // Start async fetch if not already pending
    requestFilePreview(fileId);
    return QImage(); // empty = show placeholder
}

void ChatPainter::requestFilePreview(int fileId, bool isRetry)
{
    if (!isRetry) {
        if (m_previewPending.contains(fileId))
            return;
        if (!m_model || !m_model->api())
            return;
        m_previewPending.insert(fileId);
    } else if (!m_model || !m_model->api()) {
        // Model was torn down mid-retry-cycle. Release the pending mark so
        // this fileId doesn't stay "in flight" forever.
        m_previewPending.remove(fileId);
        m_previewAttempts.remove(fileId);
        return;
    }

    ApiClient *api = m_model->api();
    QString path = QString("/index.php/core/preview?fileId=%1&x=800&y=600&a=1")
        .arg(fileId);
    QNetworkReply *reply = api->getAbsoluteUrl(path);

    connect(reply, &QNetworkReply::finished, this, [this, reply, fileId, account = m_accountGen]() {
        reply->deleteLater();
        if (account != m_accountGen) return;   // the same number is another file there

        if (reply->error() != QNetworkReply::NoError) {
            // Don't cache on failure — NC's preview service often 404s the
            // first request for a just-uploaded file while it's still
            // generating the thumbnail. Retry with backoff, give up after
            // a few attempts.
            int attempts = m_previewAttempts.value(fileId, 0) + 1;
            m_previewAttempts[fileId] = attempts;
            if (attempts <= 4) {
                const int delayMs = qMin(30000, 1500 * (1 << (attempts - 1)));
                // fileId stays in m_previewPending across the backoff wait —
                // it is only released on a terminal state (below) or on
                // success. If it were cleared here, a repaint landing during
                // the wait could call fetchFilePreview() -> requestFilePreview()
                // and start a second, parallel request chain for the same file.
                QTimer::singleShot(delayMs, this, [this, fileId, account]() {
                    if (account == m_accountGen) requestFilePreview(fileId, /*isRetry=*/true);
                });
            } else {
                // Terminal state: the tombstone below makes fetchFilePreview()
                // short-circuit for this fileId forever (never calls us again),
                // so the retry counter has nothing left to count — drop it, same
                // as the success path does, or it outlives its only purpose.
                m_previewCache[fileId] = QImage();
                m_previewAttempts.remove(fileId);
                m_previewPending.remove(fileId);
                evictPreviewCache();
            }
            return;
        }

        QByteArray data = reply->readAll();
        QImage img;
        if (!img.loadFromData(data)) {
            // Also terminal (permanent decode failure, e.g. a corrupt/non-image
            // response) — same reasoning as the give-up branch above: this
            // tombstone is as permanent as that one, so it needs the same cleanup.
            m_previewCache[fileId] = QImage();
            m_previewAttempts.remove(fileId);
            m_previewPending.remove(fileId);
            evictPreviewCache();
            return;
        }
        m_previewAttempts.remove(fileId);
        m_previewPending.remove(fileId);

        m_previewCache[fileId] = img;
        qreal aspect = img.width() > 0 ? (qreal)img.height() / img.width() : 0.5;
        bool albumTile = false;
        bool plainRow = false;   // the same file shown as a lone photo too (sent twice)
        for (const MessageLayout &ml : std::as_const(m_layouts)) {
            if (ml.fileId != fileId)
                continue;
            if (ml.albumIndex >= 0)
                albumTile = true;
            else
                plainRow = true;
        }
        // An album tile is laid out on m_albumAspect, which eviction keeps: a
        // preview downloaded again after eviction is not a new shape, and a
        // full re-layout for it would be wasted. A lone photo of the same file is
        // laid out on m_previewAspect, which eviction drops, so it keeps the old
        // rule and still re-lays out from its placeholder.
        const bool previewChanged = qAbs(m_previewAspect.value(fileId, 0.0) - aspect) > 0.01;
        const bool albumChanged =
            qAbs(m_albumAspect.value(fileId, m_previewAspect.value(fileId, 0.0)) - aspect) > 0.01;
        const bool aspectChanged = (albumTile && !plainRow) ? albumChanged : previewChanged;
        m_previewAspect[fileId] = aspect;
        m_albumAspect[fileId] = aspect;
        // An album tile's preview is never the one dropped on arrival (see
        // evictPreviewCache); every other picture is evicted as it always was.
        evictPreviewCache(albumTile ? fileId : 0);

        // A photo of an album: the album changes shape, and it SHRINKS for a
        // landscape photo (it was laid out square), which the "content grew,
        // shift the scroll" rule never corrects. Keep the reader's place instead,
        // the row or photo at the top of the view, for growth and shrink alike.
        // Every other picture keeps the old rule.
        if (albumTile && aspectChanged)
            rebuildKeepingAnchor();
        else if (aspectChanged)
            rebuildAllLayouts();  // aspect ratio now known — recalculate heights
        else
            update();  // just repaint with the loaded preview
    });
}

void ChatPainter::evictPreviewCache(int keepFileId)
{
    // Called from every terminal state (success, give-up, decode-failure),
    // not just success, so a run of permanently-broken previews gets capped
    // too. Two independent triggers, deliberately handled with DIFFERENT
    // victim-selection strategies — see each phase below for why.

    // 1) COUNT trigger (kPreviewCacheMaxEntries): bounds 0-byte tombstone
    //    pileup, which the byte trigger below can't see at all. Tombstone
    //    pileup is exactly the scenario this cap exists for, so prefer
    //    evicting a tombstone (isNull()) first — it costs nothing (0 bytes)
    //    and keeps genuinely useful, byte-costly live previews in cache
    //    instead of evicting THEM to make room while tombstones sit idle.
    //    Falls back to the arbitrary bucket-order pick only if no tombstone
    //    remains (can only happen if the cache is somehow all-live at 1000+
    //    entries; in practice a full-size 800x600 preview is roughly 1-2 MB,
    //    so ~30-40 live entries already trip the 50 MB byte trigger below
    //    long before the count reaches kPreviewCacheMaxEntries).
    while (m_previewCache.size() > kPreviewCacheMaxEntries && m_previewCache.size() > 1) {
        auto victim = m_previewCache.begin();
        for (auto it = m_previewCache.begin(); it != m_previewCache.end(); ++it) {
            if (it.value().isNull()) {
                victim = it;
                break;
            }
        }
        const int evictedId = victim.key();
        m_previewCache.erase(victim);
        m_previewAspect.remove(evictedId);
    }

    // 2) BYTE trigger (50 MB budget): bounds live-preview memory. Tombstones
    //    contribute 0 bytes, so preferring them here would be pointless work
    //    that never reduces totalBytes — keep the original arbitrary
    //    bucket-order eviction. NOTE: despite the shape of this loop,
    //    m_previewCache.begin() is QHash bucket order, not insertion/age
    //    order — this evicts an arbitrary entry each pass, not literally the
    //    oldest one.
    qint64 totalBytes = 0;
    for (auto it = m_previewCache.begin(); it != m_previewCache.end(); ++it)
        totalBytes += it.value().sizeInBytes();
    while (totalBytes > 50 * 1024 * 1024 && m_previewCache.size() > 1) {
        // Never the preview that has just arrived (keepFileId): dropped before it
        // was ever painted, it was asked for again on the next paint, arrived,
        // and was dropped again, the same QHash order picking it every time.
        auto victim = m_previewCache.begin();
        if (victim.key() == keepFileId && keepFileId != 0)
            ++victim;
        if (victim == m_previewCache.end())
            break;
        const int evictedId = victim.key();
        totalBytes -= victim.value().sizeInBytes();
        m_previewCache.erase(victim);
        // Keep the aspect cache coherent: if we drop the pixels, drop the
        // remembered aspect too, so the next layout falls back to the
        // compact placeholder (imageBubble=false) and re-requests, instead
        // of an over-sized flush-image placeholder on a stale aspect.
        m_previewAspect.remove(evictedId);
    }
}

// ─── Twemoji overlay ────────────────────────────────

void ChatPainter::drawEmoji(QPainter *p, const QString &codepoints, const QRectF &rect)
{
    QPixmap pm = EmojiData::pixmapFor(codepoints, int(rect.height()));
    if (pm.isNull()) {
        // No Twemoji asset for this cluster — leave the system glyph visible.
        return;
    }
    // A fully opaque Twemoji PNG at the measured advance covers the system glyph.
    p->drawPixmap(rect.topLeft(), pm.scaled(int(rect.width()), int(rect.height()),
                                             Qt::KeepAspectRatio, Qt::SmoothTransformation));
}

// Find the QTextLine within `layout` that contains the character offset `relPos`.
// Returns an invalid line if none matches (e.g. offset past the layout).
static QTextLine findLineForOffset(QTextLayout *layout, int relPos)
{
    for (int li = 0; li < layout->lineCount(); ++li) {
        QTextLine candidate = layout->lineAt(li);
        int ts = candidate.textStart();
        if (relPos >= ts && relPos < ts + candidate.textLength())
            return candidate;
    }
    return QTextLine();
}

void ChatPainter::paintMessageEmojis(QPainter *p, const MessageLayout &ml, qreal offsetY)
{
    if (ml.emojiRuns.isEmpty() || !ml.bodyDoc) return;

    const qreal bodyLeft = ml.bodyRect.left();
    const qreal bodyTop  = ml.bodyRect.top() + offsetY;
    const QFontMetricsF fm(ml.bodyDoc->defaultFont());
    // An emoji in a code block scrolled sideways moves with its line and is cut
    // at the panel like the text under it.
    const QVector<CodeScroll> scrolls = codeScrollsFor(ml);

    for (const auto &r : ml.emojiRuns) {
        QTextBlock block = ml.bodyDoc->findBlock(r.docPosition);
        if (!block.isValid()) continue;
        QTextLayout *blkLay = block.layout();
        if (!blkLay) continue;

        int relPos = r.docPosition - block.position();
        QTextLine line = findLineForOffset(blkLay, relPos);
        if (!line.isValid()) continue;

        qreal x = bodyLeft + blkLay->position().x() + line.cursorToX(relPos);
        qreal y = bodyTop + blkLay->position().y() + line.y();
        qreal h = line.height();

        // Measure advance width of the original cluster in the body font.
        qreal w = fm.horizontalAdvance(r.codepoints);
        if (w <= 0) w = h * 1.1;

        const CodeScroll *scrolled = nullptr;
        for (const CodeScroll &s : scrolls) {
            if (s.blockPosition == block.position()) {
                scrolled = &s;
                break;
            }
        }
        if (!scrolled) {
            drawEmoji(p, r.codepoints, QRectF(x, y, w, h));
            continue;
        }
        const QRectF er(x - scrolled->offset, y, w, h);
        const QRectF visible = scrolled->panel.translated(0, offsetY);
        if (!visible.intersects(er))
            continue;
        p->save();
        p->setClipRect(visible, Qt::IntersectClip);
        drawEmoji(p, r.codepoints, er);
        p->restore();
    }
}
