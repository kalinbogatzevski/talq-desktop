#include "LayoutEngine.h"
#include "core/AlbumLogic.h"
#include "core/ClientRef.h"
#include "core/StickerStore.h"
#include "BodyDoc.h"
#include "core/EmojiData.h"
#include "models/MessageListModel.h"
#include <QFontMetrics>
#include <QTextBoundaryFinder>
#include <QTextDocument>
#include <QRegularExpression>
#include <QtMath>

static const QRegularExpression s_htmlTagRe(QStringLiteral("<[^>]*>"));

// The message's own data, copied from the model for painting. Shared by a
// single row and an album's rows, so the two cannot read a field differently.
static void readModelRow(MessageLayout &ml, QAbstractListModel *model, int modelRow,
                         const QString &myUserId)
{
    ml.modelRow = modelRow;
    auto idx = model->index(modelRow);
    ml.messageId    = model->data(idx, MessageListModel::IdRole).toInt();
    ml.actorName    = model->data(idx, MessageListModel::ActorNameRole).toString();
    ml.actorId      = model->data(idx, MessageListModel::ActorIdRole).toString();
    ml.bodyHtml     = model->data(idx, MessageListModel::MessageTextRole).toString();
    ml.timeString          = model->data(idx, MessageListModel::TimeStringRole).toString();
    ml.timestamp           = model->data(idx, MessageListModel::TimestampRole).toLongLong();
    ml.lastEditTimestamp   = model->data(idx, MessageListModel::LastEditTimestampRole).toLongLong();
    ml.sentWith            = talq::clientref::label(model->data(idx, MessageListModel::ReferenceIdRole).toString());
    ml.isSystem     = model->data(idx, MessageListModel::IsSystemRole).toBool();
    ml.isVoiceMessage = model->data(idx, MessageListModel::MessageTypeRole).toString()
        == QLatin1String("voice-message");
    ml.showDateSep  = model->data(idx, MessageListModel::ShowDateSeparatorRole).toBool();
    ml.dateString   = model->data(idx, MessageListModel::DateStringRole).toString();
    ml.isRead       = model->data(idx, MessageListModel::IsReadRole).toBool();
    ml.sendStatus   = model->data(idx, MessageListModel::SendStatusRole).toString();
    ml.replyToAuthor = model->data(idx, MessageListModel::ReplyToAuthorRole).toString();
    ml.replyToId     = model->data(idx, MessageListModel::ReplyToIdRole).toInt();
    ml.replyToText  = model->data(idx, MessageListModel::ReplyToTextRole).toString();
    if (const QString ref = model->data(idx, MessageListModel::ReplyToReferenceRole).toString();
        !ml.replyToText.isEmpty() && ref.startsWith(QLatin1String("talq-st/"))) {
        auto &store = talq::stickers::Store::instance();
        ml.replyToSticker = store.keyForMessage(ref, ml.replyToText);
        if (const auto *s = store.find(ml.replyToSticker)) ml.replyToText = s->name;
    }
    ml.reactions    = model->data(idx, MessageListModel::ReactionsRole).toString();
    ml.reactionsSelf = model->data(idx, MessageListModel::ReactionsSelfRole).toStringList();
    ml.pollId       = model->data(idx, MessageListModel::PollIdRole).toInt();
    ml.pollQuestion = model->data(idx, MessageListModel::PollQuestionRole).toString();
    ml.previewUrls  = model->data(idx, MessageListModel::LinkPreviewUrlsRole).toStringList();

    // File attachment
    ml.hasFile  = model->data(idx, MessageListModel::HasFileRole).toBool();
    ml.fileId   = model->data(idx, MessageListModel::FileIdRole).toInt();
    ml.fileName = model->data(idx, MessageListModel::FileNameRole).toString();
    ml.filePath = model->data(idx, MessageListModel::FilePathRole).toString();
    ml.filePermissions = model->data(idx, MessageListModel::FilePermissionsRole).toInt();
    ml.fileMime = model->data(idx, MessageListModel::FileMimeRole).toString();
    ml.fileSize = model->data(idx, MessageListModel::FileSizeRole).toLongLong();
    ml.fileHideDownload =
        model->data(idx, MessageListModel::FileHideDownloadRole).toBool();
    ml.fileHasPreview = !model->data(idx, MessageListModel::FilePreviewRole).toString().isEmpty();
    ml.fileEtag = model->data(idx, MessageListModel::FileEtagRole).toString();

    ml.isOwn = (ml.actorId == myUserId);

    if (!ml.hasFile && !ml.isSystem && ml.pollId <= 0) {
        const QString ref = model->data(idx, MessageListModel::ReferenceIdRole).toString();
        if (ref.startsWith(QLatin1String("talq-st/")))
            ml.sticker = talq::stickers::Store::instance().keyForMessage(ref, QString(ml.bodyHtml).remove(s_htmlTagRe));
    }
}

// The width a reply quote would like: author and text on one measure, and a quoted sticker's picture before them.
static qreal wantedQuoteWidth(const MessageLayout &ml, const QFontMetrics &fm)
{
    return fm.horizontalAdvance(ml.replyToAuthor + ": " + ml.replyToText) + 20
        + (ml.replyToSticker.isEmpty() ? 0 : fm.height() * 2 + 12);
}

// Where the emoji clusters of the body are (read-only; no document mutation).
static void collectEmojiRuns(MessageLayout &ml)
{
    if (!ml.bodyDoc)
        return;
    QString plain = ml.bodyDoc->toPlainText();
    QTextBoundaryFinder bf(QTextBoundaryFinder::Grapheme, plain);
    int start = 0;
    bf.setPosition(0);
    int next = bf.toNextBoundary();
    while (next != -1) {
        int end = next;
        QString cluster = plain.mid(start, end - start);
        if (EmojiData::isEmojiCluster(cluster)) {
            ml.emojiRuns.append({start, cluster});
        }
        start = end;
        next = bf.toNextBoundary();
    }
}

// A lone video with a server preview: drawn as its picture with a play mark,
// like an album's video tile. Without a preview it stays the file pill.
static bool isVideoPoster(const MessageLayout &ml)
{
    return ml.hasFile && ml.albumIndex < 0 && ml.fileHasPreview
        && ml.fileMime.startsWith(QLatin1String("video/"));
}

// The body of a file message the sender wrote nothing to: Message::fromJson
// turns the server's "{file}" into "📄 <name>". Under a voice card or a video
// poster that line only repeats what the card shows, so the layout leaves it
// out of the DOCUMENT; ml.bodyHtml stays as it is for copy, reply and forward.
static bool bodyIsOnlyFileName(const MessageLayout &ml)
{
    if (!ml.hasFile || ml.fileName.isEmpty())
        return false;
    QString text = ml.bodyHtml;
    text.remove(s_htmlTagRe);
    return text.trimmed() == QStringLiteral("\U0001F4C4 ") + ml.fileName.toHtmlEscaped();
}

std::pair<qreal, qreal> LayoutEngine::fileRectSize(
    const QString &mime, qreal maxWidth, qreal maxThumbW,
    qreal maxThumbH, qreal imageAspectRatio, bool videoPoster)
{
    bool isImage = mime.startsWith(QLatin1String("image/"));
    // A video poster whose preview has not arrived yet is laid out 16:9, the
    // usual shape of a video; the preview's own shape replaces it when it lands
    // (ChatPainter re-lays the row out, as for a picture).
    if (videoPoster && imageAspectRatio <= 0.01)
        imageAspectRatio = 9.0 / 16.0;
    if ((isImage || videoPoster) && imageAspectRatio > 0.01) {
        // imageAspectRatio is height/width. Size the rect TIGHT to the image:
        // begin from the max thumb width, and if the resulting height would
        // exceed the cap (portrait / tall images) shrink the WIDTH back to keep
        // the aspect ratio. Otherwise a tall image sits centred inside an
        // over-wide rect, leaving dead space on both sides (and the bubble
        // around it inherits that wasted width).
        qreal w = qMin(maxWidth, maxThumbW);
        qreal h = w * imageAspectRatio;
        if (h > maxThumbH) {
            h = maxThumbH;
            w = h / imageAspectRatio;
        }
        return {w, h};
    }
    // An audio attachment is a transport, not a document: a play control, a
    // waveform, the speed and a line with its length. It gets a fixed compact
    // width rather than the full content width -- a 40-second voice note
    // stretched across the whole bubble reads as a much longer recording than
    // it is. ChatPainter::voiceCardRects divides it up.
    if (mime.startsWith(QLatin1String("audio/")))
        return {qMin(maxWidth, kVoiceCardWidth), 64.0};

    return {maxWidth, 44.0};
}

MessageLayout LayoutEngine::computeLayout(
    QAbstractListModel *model,
    int modelRow,
    qreal width,
    const PainterTheme &theme,
    qreal startY,
    const QString &myUserId,
    const QString &prevActorId,
    qint64 prevTimestamp,
    bool prevIsSystem,
    qreal imageAspectRatio,
    const QVector<talq::linkpreview::ReadyCard> &linkCards,
    const RowView &transcript)
{
    MessageLayout ml;
    ml.totalY = startY;

    // Fetch data from model
    readModelRow(ml, model, modelRow, myUserId);

    // Grouping: same author, within 300s, neither is system
    ml.isGrouped = !ml.isSystem && !prevIsSystem
        && !ml.actorId.isEmpty() && ml.actorId == prevActorId
        && prevTimestamp > 0 && qAbs(ml.timestamp - prevTimestamp) < 300;

    // If showing date separator, never group
    if (ml.showDateSep)
        ml.isGrouped = false;

    const qreal margin = PainterTheme::spacingNormal;  // 12px outer margin
    const qreal bubbleMaxWidth = width * 0.75;
    const qreal bubblePadX = 10;  // horizontal padding inside bubble
    const qreal bubblePadTop = 6;  // vertical padding top inside bubble
    const qreal bubblePadBottom = 6;  // vertical padding bottom inside bubble
    const qreal avatarCol = PainterTheme::avatarSize + PainterTheme::avatarGap;  // 44px
    qreal y = startY;

    // ── Date separator ──
    if (ml.showDateSep) {
        QFontMetrics fm(theme.dateSepFont());
        int pillTextW = fm.horizontalAdvance(ml.dateString);
        int pillW = pillTextW + PainterTheme::spacingXLarge;

        ml.dateSepRect = QRectF(
            (width - pillW) / 2.0,
            y + (PainterTheme::dateSepHeight - PainterTheme::datePillHeight) / 2.0,
            pillW,
            PainterTheme::datePillHeight
        );
        ml.dateSepTextRect = ml.dateSepRect; // text centered inside pill

        y += PainterTheme::dateSepHeight;
    }

    // ── System message ──
    if (ml.isSystem) {
        QFontMetrics fm(theme.systemFont());
        int textH = fm.height();
        ml.bodyRect = QRectF(0, y + 8, width, textH);
        y += textH + 16;
        ml.totalHeight = y - startY;
        return ml;
    }

    // ── Spacing between messages ──
    y += ml.isGrouped ? PainterTheme::messageSpacingGrouped
                      : PainterTheme::messageSpacingNormal;

    // Skip empty messages — prevents empty gaps. A poll has no text of its own
    // (its question is drawn in the poll card), so it must never count as empty:
    // until 1.7.6 every poll was laid out at height 0 and never shown.
    {
        QString strippedBody = ml.bodyHtml;
        strippedBody.remove(s_htmlTagRe);
        strippedBody = strippedBody.trimmed();
        bool hasRealFile = ml.hasFile && !ml.fileName.isEmpty();
        if (strippedBody.isEmpty() && !hasRealFile && ml.pollId <= 0
            && ml.replyToText.isEmpty()) {
            ml.totalHeight = ml.showDateSep ? (y - startY) : 0;
            return ml;
        }
    }

    // ── Layout constants (shared by own and other messages) ──
    // Both own and other messages use the same left-aligned layout:
    //   [margin][avatar 36px][avatarGap 8px][bubblePadX][content][bubblePadX]
    //   Avatar column always reserved even for grouped messages.
    //   Bubble background spans from bubbleLeft to bubbleLeft + bubbleW.
    //   Content sits inside bubble with bubblePadX horizontal padding.

    qreal bubbleLeft = margin + avatarCol;          // where bubble background starts
    qreal contentX = bubbleLeft + bubblePadX;        // where text/content starts
    qreal maxContentW = qMax(40.0, bubbleMaxWidth - avatarCol - margin - 2 * bubblePadX);

    QFontMetrics fmName(theme.nameFont());
    QFontMetrics fmTime(theme.timeFont());
    qreal timeW = fmTime.horizontalAdvance(ml.timeString) + (ml.isOwn ? 20 : 8);

    // ── Avatar (non-grouped) ──
    if (!ml.isGrouped) {
        ml.avatarRect = QRectF(margin, y, PainterTheme::avatarSize, PainterTheme::avatarSize);
    }

    // ── Author name (non-grouped, above bubble) ──
    if (!ml.isGrouped && !ml.isOwn) {
        int nameH = fmName.height();
        qreal nameW = qMin((qreal)fmName.horizontalAdvance(ml.actorName) + 4, maxContentW + 2 * bubblePadX);
        ml.nameRect = QRectF(bubbleLeft, y, nameW, nameH);
        y += nameH + 4;
    }

    // ── Sticker ──
    // The picture alone, on the chat's own ground; an answered message above it, pills and the time under it.
    if (!ml.sticker.isEmpty()) {
        const qreal side = qMin<qreal>(160.0, maxContentW + 2 * bubblePadX);
        qreal w = side;
        if (!ml.replyToText.isEmpty()) {
            const int quoteH = fmTime.height() * 2 + 12;
            const qreal quoteW = wantedQuoteWidth(ml, fmTime);
            w = qBound(side, quoteW, qMax(side, maxContentW));
            ml.quoteRect = QRectF(bubbleLeft, y, w, quoteH);
            y += quoteH + 4;
        }
        ml.stickerRect = QRectF(bubbleLeft, y, side, side);
        y += side + 2;
        if (!ml.reactions.isEmpty()) {
            w = qMax(w, qMin<qreal>(260.0, maxContentW));
            ml.reactBarRect = QRectF(bubbleLeft, y + 2, w, 24);
            y += 28;
        }
        const qreal timeRoom = qMax(side, timeW);
        ml.timeRect = QRectF(bubbleLeft + timeRoom - timeW, y, timeW, fmTime.height());
        y += fmTime.height() + 4;
        ml.contentRight = bubbleLeft + side;
        ml.totalHeight = y - startY;
        return ml;
    }

    // ── Edge-to-edge image bubble ──
    // A pure-image message (a photo with no caption, reply or reactions)
    // becomes the bubble itself: the image spans the full bubble with no inner
    // padding, rounded to the bubble radius, and the timestamp floats over the
    // bottom-right on a scrim. Removes the dead padding a photo otherwise sits
    // inside, plus the separate timestamp row beneath it.
    const bool videoPoster = isVideoPoster(ml);
    // Only the file's name in the body (see bodyIsOnlyFileName): a voice card
    // or a video poster shows the file itself, so the line is not drawn.
    const bool dropFileNameLine = bodyIsOnlyFileName(ml)
        && (videoPoster || ml.fileMime.startsWith(QLatin1String("audio/")));
    {
        QString imgBody = ml.bodyHtml;
        imgBody.remove(s_htmlTagRe);
        // A video poster takes the same edge-to-edge bubble as a photo, also
        // before its preview has come (then 16:9, see fileRectSize).
        const bool pureImage =
            ml.hasFile
            && ((ml.fileMime.startsWith(QLatin1String("image/")) && imageAspectRatio > 0.01)
                || videoPoster)
            && (imgBody.trimmed().isEmpty() || (videoPoster && dropFileNameLine))
            && ml.replyToText.isEmpty()
            && ml.reactions.isEmpty();
        if (pureImage) {
            // A video plays in its card, so an own one gets the room the others have.
            const bool small = ml.isOwn && !videoPoster;
            const qreal maxThumbW = small ? 240.0 : 380.0;
            const qreal maxThumbH = small ? 300.0 : 380.0;
            // The flush image may use the bubble's full width (no inner padding),
            // capped by the bubble's max width and the per-side thumb cap.
            const qreal imgMaxW = qMin(bubbleMaxWidth - avatarCol - margin, maxThumbW);
            auto [iw, ih] = fileRectSize(ml.fileMime, imgMaxW, imgMaxW,
                                         maxThumbH, imageAspectRatio, videoPoster);
            ml.imageBubble  = true;
            ml.bubbleRect   = QRectF(bubbleLeft, y, iw, ih);
            ml.fileRect     = ml.bubbleRect;
            ml.contentRight = bubbleLeft + iw;
            // Timestamp overlay rect, anchored bottom-right inside the image; the
            // painter draws a scrim behind it for legibility over any photo.
            const qreal pad   = 8;
            const qreal th    = fmTime.height();
            const qreal right = bubbleLeft + iw - pad;
            const qreal left  = qMax(bubbleLeft + pad, right - timeW);
            ml.timeRect = QRectF(left, y + ih - th - pad, right - left, th);
            y += ih + 2;   // inter-message gap
            ml.totalHeight = y - startY;
            return ml;
        }
    }

    // ── Measure body text ──
    // A voice message's transcript is drawn in the body document, so it can be
    // selected and copied like the text. Only the document gets it: ml.bodyHtml
    // stays the message's own (the menu's Copy, Reply and Forward read it). A div,
    // not a <p>, which Qt gives 12 px margins above and below. Server text: escaped.
    // A poll's text is only the emptied {object} placeholder: the card carries the
    // question, so the body adds no blank line under it.
    const bool pollOnly = ml.pollId > 0 && QString(ml.bodyHtml).remove(s_htmlTagRe).trimmed().isEmpty();
    QString docHtml = (dropFileNameLine || pollOnly) ? QString() : ml.bodyHtml;
    if (transcript.showText)
        docHtml += QStringLiteral("<div class='transcript'>")
            + transcript.text.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>"))
            + QStringLiteral("</div>");
    // A voice message's transcript sits in a well under the card and is as wide
    // as the card (the Android card: 272 dp with its transcript inside), so a long
    // transcript does not stretch the bubble and the card's track with it.
    const bool transcriptWell = transcript.bar && ml.fileMime.startsWith(QLatin1String("audio/"));
    const bool wellText = transcriptWell && transcript.showText && dropFileNameLine;
    const qreal wellInnerMax = qMin(maxContentW, kVoiceCardWidth) - 2 * kTranscriptWellPadX;
    ml.bodyDoc = talq::createBodyDoc(docHtml, wellText ? wellInnerMax : maxContentW, theme);
    // An empty document still measures one blank line: nothing to show takes no room.
    const bool emptyDoc = docHtml.isEmpty();
    qreal bodyIdealW = emptyDoc ? 0.0 : ml.bodyDoc->idealWidth();
    qreal bodyH = emptyDoc ? 0.0 : ml.bodyDoc->size().height();

    // ── Determine content width (shrink-to-fit) ──
    qreal neededW = qMax(bodyIdealW, timeW);
    if (!ml.replyToText.isEmpty()) {
        qreal quoteTextW = wantedQuoteWidth(ml, fmTime);
        neededW = qMax(neededW, qMin(quoteTextW, maxContentW));
    }
    if (ml.hasFile) {
        qreal maxThumbW = ml.isOwn ? 200.0 : 350.0;
        qreal maxThumbH = ml.isOwn ? 150.0 : 250.0;
        auto [fw, fh] = fileRectSize(ml.fileMime, maxContentW, maxThumbW, maxThumbH, imageAspectRatio,
                                     videoPoster);
        neededW = qMax(neededW, fw);
    }
    if (!ml.reactions.isEmpty()) neededW = qMax(neededW, 100.0);
    // A preview card needs room for its picture and a readable line of text; a
    // two-word message under a link must not squeeze the card into a sliver.
    if (!linkCards.isEmpty())
        neededW = qMax(neededW, qMin(maxContentW, talq::linkpreview::kCardMinWidth));

    // The poll card's question and its "click to vote" line need a readable width;
    // a poll has no text of its own to widen the bubble.
    if (ml.pollId > 0)
        neededW = qMax(neededW, qMin(maxContentW, kPollCardMinWidth));

    qreal contentW = qBound(80.0, neededW + 2, maxContentW);

    // Re-layout body if width changed
    if (wellText) {
        // The card's width inside the well's padding, whatever the bubble became.
        const qreal inner = qMin(contentW, kVoiceCardWidth) - 2 * kTranscriptWellPadX;
        if (qAbs(inner - wellInnerMax) > 1) {
            ml.bodyDoc = talq::createBodyDoc(docHtml, inner, theme);
            bodyH = emptyDoc ? 0.0 : ml.bodyDoc->size().height();
        }
    } else if (qAbs(contentW - maxContentW) > 1) {
        ml.bodyDoc = talq::createBodyDoc(docHtml, contentW, theme);
        bodyH = emptyDoc ? 0.0 : ml.bodyDoc->size().height();
    }

    // ── Detect emoji cluster runs (read-only; no document mutation) ──
    collectEmojiRuns(ml);

    // ── Bubble content starts here (with top padding) ──
    qreal bubbleTopY = y;
    y += bubblePadTop;

    // Reply quote
    if (!ml.replyToText.isEmpty()) {
        int quoteH = fmTime.height() * 2 + 12;
        ml.quoteRect = QRectF(contentX, y, contentW, quoteH);
        y += quoteH + 4;
    }

    // File attachment area
    if (ml.hasFile) {
        qreal maxThumbW = ml.isOwn ? 200.0 : 350.0;
        qreal maxThumbH = ml.isOwn ? 150.0 : 250.0;
        auto [fileW, fileH] = fileRectSize(ml.fileMime, contentW, maxThumbW, maxThumbH, imageAspectRatio,
                                           videoPoster);
        ml.fileRect = QRectF(contentX, y, fileW, fileH);
        y += fileH + 4;
    }

    // The Transcribe control, one line under the voice card (ChatPainter draws it).
    // With a voice card it is the top of the transcript's well (the Android
    // card's): card-wide, its controls and its text inset by the well's padding.
    qreal wellTop = -1, wellW = 0;
    if (transcript.bar) {
        if (transcriptWell) {
            wellW = ml.fileRect.isNull() ? qMin(contentW, kVoiceCardWidth) : ml.fileRect.width();
            wellTop = y;
            y = wellTop + 2;
            ml.transcriptBarRect = QRectF(contentX + kTranscriptWellPadX, y,
                                          wellW - 2 * kTranscriptWellPadX, fmTime.height() + 10);
        } else {
            ml.transcriptBarRect = QRectF(contentX, y, contentW, fmTime.height() + 8);
        }
        y += ml.transcriptBarRect.height();
    }

    // Poll card.
    //
    // A fixed-height card rather than a variable-height interactive surface:
    // the question, an icon and a "Vote" affordance, with the options and
    // results in a dialog the card opens. That keeps the bubble a predictable
    // size (the chat is laid out once and scrolled, so a row whose height
    // changes when someone votes would reflow history under the reader) and
    // keeps voting off the paint path entirely.
    if (ml.pollId > 0) {
        // The icon with two lines of question at most, one row (Vote, or the answer that
        // leads) and the line under it. What the row says never changes the height.
        QFont qf = theme.bodyFont();
        qf.setBold(true);
        const QFontMetrics qfm(qf);
        const qreal innerW = contentW - 2 * kPollCardPad - kPollIconSize - kPollCardGap;
        QRect need = qfm.boundingRect(QRect(0, 0, int(innerW), 0),
                                      Qt::TextWordWrap, ml.pollQuestion);
        const qreal qh = qMin(qreal(need.height()), qreal(qfm.lineSpacing() * 2));
        const qreal cardH = kPollCardPad + qMax(qh, kPollIconSize) + kPollCardGap + kPollRowHeight
            + 6.0 + QFontMetrics(theme.timeFont()).height() + kPollCardPad;
        ml.pollRect = QRectF(contentX, y, contentW, cardH);
        y += cardH + 4;
    }

    // Body text
    if (bodyH > 2) {
        if (wellText && wellTop >= 0)
            ml.bodyRect = QRectF(contentX + kTranscriptWellPadX, y, wellW - 2 * kTranscriptWellPadX, bodyH);
        else
            ml.bodyRect = QRectF(contentX, y, contentW, bodyH);
        y += bodyH + 2;
    }
    if (wellTop >= 0) {
        y += 4;   // the well's bottom padding
        ml.transcriptWellRect = QRectF(contentX, wellTop, wellW, y - wellTop);
        y += 4;
    }

    // Link-preview cards, under the text. Only cards the server has answered
    // for take any room, so a link that has no preview (or has not been asked
    // about yet) lays out exactly as before. The card's size comes from
    // measureCard -- the same call the painter makes -- so the two cannot drift.
    if (!linkCards.isEmpty()) {
        const qreal cardW = qMin(contentW, talq::linkpreview::kCardMaxWidth);
        for (const auto &card : linkCards) {
            const auto cm = talq::linkpreview::measureCard(theme, card, cardW);
            ml.linkCards.append({card.data.url, QRectF(contentX, y, cardW, cm.g.height)});
            y += cm.g.height + talq::linkpreview::kCardGapBelow;
        }
    }

    // Reactions
    if (!ml.reactions.isEmpty()) {
        ml.reactBarRect = QRectF(contentX, y + 2, contentW, 24);
        y += 28;
    }

    // Timestamp (right-aligned inside bubble)
    ml.timeRect = QRectF(contentX + contentW - timeW, y + 2, timeW, fmTime.height());
    y += fmTime.height() + 4;

    // ── Bottom padding ──
    y += bubblePadBottom;

    // ── Bubble rect (for painting) ──
    qreal bubbleW = contentW + 2 * bubblePadX;
    ml.bubbleRect = QRectF(bubbleLeft, bubbleTopY, bubbleW, y - bubbleTopY);
    ml.contentRight = bubbleLeft + bubbleW;

    y += 2;  // inter-message gap

    ml.totalHeight = y - startY;
    return ml;
}

QVector<MessageLayout> LayoutEngine::computeAlbumLayout(
    QAbstractListModel *model,
    const QVector<int> &modelRows,
    qreal width,
    const PainterTheme &theme,
    qreal startY,
    const QString &myUserId,
    const QString &prevActorId,
    qint64 prevTimestamp,
    bool prevIsSystem,
    const QVector<qreal> &imageAspectRatios)
{
    const int n = int(modelRows.size());
    QVector<MessageLayout> out(n);
    if (n == 0)
        return out;
    for (int k = 0; k < n; ++k) {
        readModelRow(out[k], model, modelRows.at(k), myUserId);
        out[k].albumIndex = k;
        out[k].albumCount = n;
        out[k].isGrouped = true;   // only the first row can carry the avatar and the name
    }

    MessageLayout &head = out[0];
    MessageLayout &last = out[n - 1];
    head.totalY = startY;
    // Grouping as computeLayout does it, for the first row.
    head.isGrouped = !head.isSystem && !prevIsSystem
        && !head.actorId.isEmpty() && head.actorId == prevActorId
        && prevTimestamp > 0 && qAbs(head.timestamp - prevTimestamp) < 300
        && !head.showDateSep;

    // The same constants as computeLayout: an album sits where a message's bubble would.
    const qreal margin = PainterTheme::spacingNormal;
    const qreal bubbleMaxWidth = width * 0.75;
    const qreal bubblePadX = 10;
    const qreal bubblePadTop = 6;
    const qreal bubblePadBottom = 6;
    const qreal avatarCol = PainterTheme::avatarSize + PainterTheme::avatarGap;
    const qreal bubbleLeft = margin + avatarCol;
    const qreal maxBubbleW = qMax(40.0, bubbleMaxWidth - avatarCol - margin);
    qreal y = startY;

    // ── Date separator (only the first row can have one: AlbumLogic splits there) ──
    if (head.showDateSep) {
        QFontMetrics fm(theme.dateSepFont());
        int pillW = fm.horizontalAdvance(head.dateString) + PainterTheme::spacingXLarge;
        head.dateSepRect = QRectF((width - pillW) / 2.0,
                                  y + (PainterTheme::dateSepHeight - PainterTheme::datePillHeight) / 2.0,
                                  pillW, PainterTheme::datePillHeight);
        head.dateSepTextRect = head.dateSepRect;
        y += PainterTheme::dateSepHeight;
    }

    y += head.isGrouped ? PainterTheme::messageSpacingGrouped
                        : PainterTheme::messageSpacingNormal;

    QFontMetrics fmName(theme.nameFont());
    QFontMetrics fmTime(theme.timeFont());

    if (!head.isGrouped)
        head.avatarRect = QRectF(margin, y, PainterTheme::avatarSize, PainterTheme::avatarSize);
    if (!head.isGrouped && !head.isOwn) {
        const int nameH = fmName.height();
        const qreal nameW = qMin((qreal)fmName.horizontalAdvance(head.actorName) + 4, maxBubbleW);
        head.nameRect = QRectF(bubbleLeft, y, nameW, nameH);
        y += nameH + 4;
    }

    // ── The grid ──
    // A caption or any reaction pills need a bubble behind the block to sit on;
    // a block of photos alone is drawn flush, like a single photo.
    const bool captioned = model->data(model->index(modelRows.last()), MessageListModel::AlbumMediaRole).toInt()
        == int(talq::album::Media::Captioned);
    QVector<bool> reacts(n);
    bool anyReactions = false;
    for (int k = 0; k < n; ++k) {
        reacts[k] = !out[k].reactions.isEmpty();
        anyReactions = anyReactions || reacts[k];
    }
    const bool framed = captioned || anyReactions;
    const qreal inset = framed ? 4.0 : 0.0;
    const qreal albumW = qMin(maxBubbleW, talq::album::kMaxWidth);
    QVector<qreal> aspects(n);   // width / height, as the grid wants it
    for (int k = 0; k < n; ++k) {
        const qreal hw = imageAspectRatios.value(k, 0.0);
        aspects[k] = hw > 0.01 ? 1.0 / hw : 0.0;
    }
    const talq::album::Grid grid = talq::album::layoutGrid(aspects, reacts, albumW - 2 * inset);
    const qreal blockTop = y;
    const QPointF origin(bubbleLeft + inset, y + inset);
    for (int k = 0; k < n && k < grid.tiles.size(); ++k) {
        out[k].fileRect = grid.tiles.at(k).translated(origin);
        if (!grid.strips.at(k).isNull())
            out[k].reactBarRect = grid.strips.at(k).translated(origin);
    }
    y += inset + grid.height;

    // ── The caption and the time: the last photo's ──
    const qreal timeW = fmTime.horizontalAdvance(last.timeString) + (last.isOwn ? 20 : 8);
    if (captioned) {
        const qreal textW = qMax(40.0, albumW - 2 * bubblePadX);
        last.bodyDoc = talq::createBodyDoc(last.bodyHtml, textW, theme);
        collectEmojiRuns(last);
        const qreal bodyH = last.bodyDoc->size().height();
        y += bubblePadTop;
        if (bodyH > 2) {
            last.bodyRect = QRectF(bubbleLeft + bubblePadX, y, textW, bodyH);
            y += bodyH + 2;
        }
        last.timeRect = QRectF(bubbleLeft + albumW - bubblePadX - timeW, y + 2, timeW, fmTime.height());
        y += fmTime.height() + 4 + bubblePadBottom;
    } else {
        // Floated over the last photo on a scrim, as on a single photo (imageBubble).
        last.imageBubble = true;
        const QRectF t = last.fileRect;
        const qreal pad = 8;
        const qreal th = fmTime.height();
        const qreal right = t.right() - pad;
        const qreal left = qMax(t.left() + pad, right - timeW);
        last.timeRect = QRectF(left, t.bottom() - th - pad, right - left, th);
        y += inset;
    }

    const QRectF block(bubbleLeft, blockTop, albumW, y - blockTop);
    for (MessageLayout &ml : out) {
        ml.albumRect = block;
        ml.contentRight = bubbleLeft + albumW;
    }
    head.albumFramed = framed;

    y += 2;  // inter-message gap
    head.totalHeight = y - startY;
    for (int k = 1; k < n; ++k) {
        out[k].totalY = y;          // the block's end: no row of its own to hit
        out[k].totalHeight = 0;
    }
    return out;
}
