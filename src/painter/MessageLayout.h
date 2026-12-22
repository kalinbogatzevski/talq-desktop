#pragma once

#include <QRectF>
#include <QString>
#include <QStringList>
#include <QTextDocument>
#include <QVector>
#include <memory>

/**
 * Hit region for future click handling (Phase 7).
 */
struct HitRegion {
    enum Type { None, Avatar, Name, Body, Time, Quote, Reaction, Link };
    Type type = None;
    QRectF rect;
    QString data;  // URL for links, emoji for reactions, etc.
};

/**
 * Location of one emoji grapheme cluster inside a message's body document.
 * LayoutEngine scans the document at layout time and records the position
 * without mutating the text; ChatPainter overlays a Twemoji pixmap at that
 * position during paintEvent. docPosition is valid as long as bodyDoc is
 * not re-laid-out after the runs are populated.
 */
struct EmojiRun {
    int docPosition;       // char offset in bodyDoc->toPlainText()
    QString codepoints;    // the full grapheme cluster
};

/**
 * One link-preview card under a message's text. `url` is the address the
 * sender typed (what a click opens); `rect` is canvas-absolute like every other
 * rect here, so translateLayoutY moves it with the row.
 */
struct LinkCardSlot {
    QString url;
    QRectF rect;
};

/**
 * Pre-computed layout for a single message, produced by LayoutEngine.
 * All Y coordinates are absolute (document-space), not viewport-relative.
 */
// The voice card's width, and the inner padding of the transcript's well under
// it. Kept as close as possible to the Android card (272 dp, well padding 7 dp):
// the two apps' voice messages are meant to look the same.
constexpr qreal kVoiceCardWidth = 300.0;
// The narrowest a poll card gets (its question and the answer that leads).
constexpr qreal kPollCardMinWidth = 320.0;
constexpr qreal kPollCardPad = 12.0;
constexpr qreal kPollCardGap = 10.0;
constexpr qreal kPollIconSize = 34.0;
constexpr qreal kPollRowHeight = 34.0;
constexpr qreal kTranscriptWellPadX = 8.0;

struct MessageLayout
{
    // ── Identity ──
    int messageId = 0;
    int modelRow = 0;       // row in the model (newest-first)

    // ── Flags ──
    bool isOwn = false;
    bool isGrouped = false;
    bool isSystem = false;
    bool isVoiceMessage = false;
    bool showDateSep = false;

    // ── Text data (copied from model for painting) ──
    QString actorName;
    QString actorId;
    QString bodyHtml;       // message text (HTML)
    QString timeString;
    qint64 timestamp = 0;
    qint64 lastEditTimestamp = 0;
    QString sentWith;       // the app that sent it ("TalQ desktop 1.0.3"), empty when it does not say
    QString dateString;
    QString sendStatus;
    bool isRead = false;

    // ── Reply quote data ──
    // Parent message id. Non-zero exactly when a quote is drawn, so the
    // clickable region and the visible quote can never disagree.
    int replyToId = 0;
    QString replyToAuthor;
    QString replyToText;
    QString replyToSticker;   // the quoted sticker's key; replyToText is then its name

    // ── Reactions data ──
    QString reactions;

    // ── File attachment data ──
    bool hasFile = false;
    int fileId = 0;
    QString fileName;
    // Path and permissions in the reader's Files, used to choose the forward path.
    QString filePath;
    int filePermissions = 0;
    // Emoji the CURRENT user has reacted with, so their own pills can be
    // marked. Without it a pill cannot say whether you are in the count.
    QStringList reactionsSelf;
    // Poll card. pollId > 0 means this row renders a poll instead of prose.
    int pollId = 0;
    QString pollQuestion;
    QRectF pollRect;
    QString fileMime;
    qint64 fileSize = 0;
    // The sharer asked this attachment not be offered for download. Carried
    // into the layout so the context menu can drop the entry without having
    // to reach back into the model.
    bool fileHideDownload = false;
    // The server said it can make a preview of the file ("preview-available").
    // An album's video tile asks for one only then: most servers make none for
    // videos, and every ask would be answered 404 four times over.
    bool fileHasPreview = false;
    // The file's version as the server sent it (may be empty): the voice card's
    // waveform is cached per file id AND etag, so an edited file is measured again.
    QString fileEtag;

    // ── Geometry (absolute Y in document space) ──
    qreal totalY = 0;
    qreal totalHeight = 0;

    // Date separator (if showDateSep)
    QRectF dateSepRect;     // the pill background
    QRectF dateSepTextRect; // text inside the pill

    bool showUnreadSep = false;
    QRectF unreadSepRect;   // horizontal strip where the "New messages" pill sits

    // Avatar (others, non-grouped only)
    QRectF avatarRect;

    // Author name (others, non-grouped only)
    QRectF nameRect;

    // Message body (text)
    QRectF bodyRect;

    // Bubble rect (own messages get a rounded-rect background)
    QRectF bubbleRect;
    qreal contentRight = 0;  // right edge of actual content (for hover bar positioning)

    // Timestamp
    QRectF timeRect;

    // Reply quote (if present) — painted but not interactive yet
    QRectF quoteRect;

    // File attachment area
    QRectF fileRect;        // image preview or file pill rect
    QRectF transcriptBarRect;   // a voice message's Transcribe control (null: none)
    QRectF transcriptWellRect;  // the bordered well around that control and the transcript (null: none)

    // Edge-to-edge image: a pure-image message (no caption / reply / reactions)
    // where the image IS the bubble — drawn flush to the bubble edges, rounded
    // to the bubble radius, with the timestamp floated over the bottom-right on
    // a scrim. Set by LayoutEngine; consumed by ChatPainter.
    bool imageBubble = false;

    // A sticker (core/StickerStore.h): its key, and where the picture stands. No bubble around it.
    QString sticker;
    QRectF stickerRect;

    // Link previews. previewUrls are the addresses in the message that MAY get a
    // card (the painter asks the server about those that scroll into view);
    // linkCards are the ones the server has answered for, each with its rect.
    QStringList previewUrls;
    QVector<LinkCardSlot> linkCards;

    // Reactions bar
    QRectF reactBarRect;

    // ── Album (core/AlbumLogic.h) ──
    // A run of photos/videos drawn as one grid. Every row of the run keeps its
    // OWN layout -- its data, its tile in fileRect, its pills in reactBarRect,
    // and on the last row the caption (bodyRect) and the time -- so a click, a
    // menu, a reaction or a jump acts on that one photo. Only the FIRST row
    // takes height (totalHeight covers the whole block); the others sit at the
    // block's end with totalHeight 0, so layoutIndexAtY never lands on them and
    // ChatPainter::rowAt finds them by their tile.
    int albumIndex = -1;        // place in the album, 0 = the row with the height; -1 = not in one
    int albumCount = 0;         // rows in the album (on every row of it)
    QRectF albumRect;           // the whole block (grid, pills, caption, time), on every row of it
    bool albumFramed = false;   // first row: a bubble behind the block (a caption or reactions need one)

    // ── Cached rich-text document for body ──
    std::shared_ptr<QTextDocument> bodyDoc;

    // ── Emoji runs (populated by LayoutEngine, consumed by ChatPainter) ──
    QVector<EmojiRun> emojiRuns;

    // ── Hit regions (populated for future phases) ──
    // Kept minimal for now
};
