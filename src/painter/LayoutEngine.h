#pragma once

#include "MessageLayout.h"
#include "PainterTheme.h"
#include "painter/LinkCardLayout.h"
#include <QAbstractListModel>

/**
 * Computes MessageLayout structs from model data.
 * Handles text measurement via QTextDocument, geometry for avatars,
 * names, bubbles, timestamps, reply quotes, and date separators.
 */
class LayoutEngine
{
public:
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
        const QVector<talq::linkpreview::ReadyCard> &linkCards = {}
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

    /** Compute file attachment rect size. Returns {width, height}. */
    static std::pair<qreal, qreal> fileRectSize(
        const QString &mime, qreal maxWidth, qreal maxThumbW,
        qreal maxThumbH, qreal imageAspectRatio);
};
