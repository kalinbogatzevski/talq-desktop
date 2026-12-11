#pragma once

#include "MessageLayout.h"
#include "PainterTheme.h"
#include "painter/LinkCardLayout.h"
#include <QAbstractListModel>

// A voice message's Transcribe control: whether the row has the control line
// (`bar`) and whether the transcript `text` is shown in the body (`showText`).
// ChatPainter fills it from VoiceTranscriptService, so layout stays off the network.
// Declared outside LayoutEngine: a nested struct with member initialisers is not
// complete inside its own class, so `= {}` could not be its default argument there.
struct LayoutTranscriptView {
    bool bar = false;
    bool showText = false;
    QString text;
};

/**
 * Computes MessageLayout structs from model data.
 * Handles text measurement via QTextDocument, geometry for avatars,
 * names, bubbles, timestamps, reply quotes, and date separators.
 */
class LayoutEngine
{
public:
    using RowView = LayoutTranscriptView;
    /**
     * Compute layout for a single message.
     *
     * @param model       The message list model
     * @param modelRow    Row index in the model (newest-first)
     * @param width       Available width for the entire chat area
     * @param theme       Current theme for colors/fonts/spacing
     * @param startY      Y position where this message starts (document space)
     * @param myUserId    Current user's ID (to determine own vs other)
     * @param prevActorId actorId of the previous message (for grouping, empty if none)
     * @param prevTimestamp timestamp of the previous message (for grouping, 0 if none)
     * @param prevIsSystem whether the previous message was a system message
     * @return Fully computed MessageLayout
     */
    static MessageLayout computeLayout(
        QAbstractListModel *model,
        int modelRow,
        qreal width,
        const PainterTheme &theme,
        qreal startY,
        const QString &myUserId,
        const QString &prevActorId,
        qint64 prevTimestamp,
        bool prevIsSystem,
        qreal imageAspectRatio = 0.0,  // height/width, 0 = unknown (compact placeholder)
        // Link-preview cards the server has answered for, in message order. Only
        // these take room; the caller (ChatPainter) fetches them from its
        // LinkPreviewService, so this class stays free of the network.
        const QVector<talq::linkpreview::ReadyCard> &linkCards = {},
        const RowView &transcript = {}
    );

    /**
     * Lay out an album (core/AlbumLogic.h): the rows `modelRows` (oldest
     * first, already known to be one album) drawn as one grid. Returns one
     * layout per row; the first takes the whole block's height, the others
     * take none (see MessageLayout's album fields). The grouping inputs are
     * those of the first row, as for computeLayout; `imageAspectRatios` are
     * height/width per row, 0 = unknown.
     */
    static QVector<MessageLayout> computeAlbumLayout(
        QAbstractListModel *model,
        const QVector<int> &modelRows,
        qreal width,
        const PainterTheme &theme,
        qreal startY,
        const QString &myUserId,
        const QString &prevActorId,
        qint64 prevTimestamp,
        bool prevIsSystem,
        const QVector<qreal> &imageAspectRatios
    );

private:
    // The body document is built by talq::createBodyDoc (BodyDoc.h), a free
    // function so tests can call the real recipe without this class's
    // dependencies.

    /** Compute file attachment rect size. Returns {width, height}.
     *  `videoPoster`: a lone video the server makes a preview of, sized like a
     *  picture (16:9 until the preview's own shape is known). */
    static std::pair<qreal, qreal> fileRectSize(
        const QString &mime, qreal maxWidth, qreal maxThumbW,
        qreal maxThumbH, qreal imageAspectRatio, bool videoPoster = false);
};
