// Photo albums (#168): a run of pictures and videos one person sent in a row is shown as ONE
// gallery block instead of a stack of single photos. Each photo stays its own message on the server
// (Talk has no album type), so other clients show separate messages; this is purely how TalQ draws
// them. Pure and Qt-Core-only, tested by tests/album_logic_test.cpp.
//
// THE RULE (the same in TalQ for Android, talq.core.model.Albums.kt). An album is a run of 2 to 10
// consecutive messages of ONE view (the model already holds one chat and one topic/tab; the topic id
// is compared too, for a view that mixes topics) where every message:
//   * is a single picture or video: exactly one rich object of type "file", the server's own "file"
//     parameter, with an image/* or video/* mimetype;
//   * is from the same actor (type and id) as the one before it;
//   * was posted within kMaxGapSecs of the one before it;
//   * is not a reply/quote, not a forward, not deleted, and has a server id (an unsent row never joins);
//   * has no text, except the LAST one: a captioned message may end a run but never sits inside one
//     (it closes the run it joins).
// Anything else between two photos (text, a system line, any row the model holds) ends the run, and so
// does a line the view draws above a message (a new day, the "New messages" divider): an album never
// spans one, so those lines stay exactly above the message they belong to. An 11th photo starts a new
// run; a run of one is drawn as a normal message.
//
// Forwards: Talk 24 has no forward concept (core/ForwardLogic.h). A forwarded attachment is an
// ordinary re-share, indistinguishable from a fresh one, so `forward` is only ever set for what can
// be recognised; it stays in the rule so the two apps keep one shape.

#pragma once

#include <QJsonObject>
#include <QRectF>
#include <QString>
#include <QVector>
#include <QtGlobal>
#include <QtMath>

namespace talq::album {

constexpr int kMinItems = 2;
constexpr int kMaxItems = 10;
// The longest pause between two photos of one album: an upload of several files goes one file after
// another (MessageListModel's queue), and two minutes covers a slow one without gluing together photos
// sent minutes apart on purpose.
constexpr qint64 kMaxGapSecs = 120;

// What one message is, as far as an album is concerned.
enum class Media { None = 0, Plain = 1, Captioned = 2 };

inline bool isAlbumMime(const QString &mime)
{
    return mime.startsWith(QLatin1String("image/")) || mime.startsWith(QLatin1String("video/"));
}

// `rawMessage` is the text as the SERVER sent it ("{file}" for a file with no caption), never the
// rendered Message::message: there a video's {file} has become its name, so it would read as
// captioned. `params` is the message's messageParameters.
inline Media mediaOf(const QString &rawMessage, const QJsonObject &params)
{
    const QString fileType = QStringLiteral("file");
    int files = 0;
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        if (it.value().toObject().value(QStringLiteral("type")).toString() == fileType)
            ++files;
    }
    const QJsonObject file = params.value(fileType).toObject();
    if (files != 1 || file.value(QStringLiteral("type")).toString() != fileType)
        return Media::None;
    if (!isAlbumMime(file.value(QStringLiteral("mimetype")).toString()))
        return Media::None;
    const QString text = rawMessage.trimmed();
    return (text.isEmpty() || text == QLatin1String("{file}")) ? Media::Plain : Media::Captioned;
}

// One row of the view, oldest first.
struct Item {
    int id = 0;               // the server's id; a pending send (0 or negative) never joins
    QString actor;            // actor type and id together ("users/alice")
    int threadId = 0;         // the topic the message is in (0 = none)
    qint64 timestamp = 0;     // seconds
    Media media = Media::None;
    bool reply = false;       // quotes another message
    bool forward = false;
    bool deleted = false;
    bool lineAbove = false;   // the view draws a new-day or "New messages" line above it (or the
                              // "New messages" line was there earlier while the chat stayed open)
};

// An album: `count` rows from `first`, an index into the items given.
struct Run {
    int first = 0;
    int count = 0;
};

inline bool canBeInAlbum(const Item &it)
{
    return it.id > 0 && it.media != Media::None && !it.reply && !it.forward && !it.deleted;
}

// Whether `next` may follow `prev` inside one album (both already known to be album material).
inline bool follows(const Item &prev, const Item &next)
{
    // 0 to 120 s after the previous one, as TalQ for Android (talq.core.model.Albums.kt): a
    // message that is OLDER than the one before it (out of order) ends the album.
    const qint64 gap = next.timestamp - prev.timestamp;
    return !next.lineAbove && next.actor == prev.actor && next.threadId == prev.threadId
        && gap >= 0 && gap <= kMaxGapSecs;
}

// Every album in `items` (oldest first), in order. Rows not in a returned run are drawn as before.
inline QVector<Run> findAlbums(const QVector<Item> &items)
{
    QVector<Run> out;
    int start = -1;
    int len = 0;
    const auto close = [&]() {
        if (len >= kMinItems)
            out.append(Run{start, len});
        start = -1;
        len = 0;
    };
    for (int i = 0; i < items.size(); ++i) {
        const Item &it = items.at(i);
        if (!canBeInAlbum(it)) {
            close();
            continue;
        }
        // The run is open only while its last row has no caption (a caption closes it below).
        const bool joins = len > 0 && len < kMaxItems && follows(items.at(i - 1), it);
        if (!joins) {
            close();
            start = i;
        }
        ++len;
        if (it.media == Media::Captioned)
            close();               // the caption is the album's last word
    }
    close();
    return out;
}

// What the picture viewer steps through (ChatPainter::albumPicturesFor -> ImageViewerDialog).
struct MediaItem {
    int fileId = 0;
    QString fileName;
    QString mime;
};

// ── The grid ────────────────────────────────────────────────────────────────
// Where each tile of an album goes, relative to the grid's top-left, inside `width`.
//   1-2  side by side, one row, each as wide as its picture's shape asks at a common height;
//   3    one big tile on the left, two stacked on the right;
//   4    2 x 2, equal squares;
//   5-10 rows of 2 or 3 (the rows of 2 first, so the first photos are the larger), each row filled
//        edge to edge like the 2-row above.
// A tile's picture is CROPPED to the tile, never stretched, so a row's height is kept between
// sensible bounds and a shape outside kMinAspect..kMaxAspect is treated as that bound. A tile whose
// message has reactions gets a strip under it for its own pills (the reactions stay per photo), and
// the band of tiles it is in grows by kStripH.

constexpr qreal kGap = 2.0;
constexpr qreal kStripH = 28.0;      // a reaction bar (24) and its gap, as under a message's text
constexpr qreal kMinAspect = 2.0 / 3.0;
constexpr qreal kMaxAspect = 1.5;
constexpr qreal kMaxWidth = 380.0;   // the widest an album is drawn: a single photo's own cap

struct Grid {
    QVector<QRectF> tiles;           // one per item
    QVector<QRectF> strips;          // the reaction bar under each tile; null when it has none
    qreal height = 0;
};

// Width over height, 0 (unknown: the preview has not arrived) read as square.
inline qreal tileAspect(qreal widthOverHeight)
{
    return widthOverHeight > 0.01 ? qBound(kMinAspect, widthOverHeight, kMaxAspect) : 1.0;
}

// How many tiles each row of a 5-10 album holds.
inline QVector<int> rowSizes(int n)
{
    QVector<int> rows;
    int rest = n;
    if (n % 3 == 1 && n >= 4) {
        rows << 2 << 2;
        rest -= 4;
    } else if (n % 3 == 2) {
        rows << 2;
        rest -= 2;
    }
    while (rest > 0) {
        rows << qMin(3, rest);
        rest -= 3;
    }
    return rows;
}

namespace detail {
// One band of tiles side by side filling `width`, at `top`, heights equal. Returns the band's height.
inline qreal layRow(Grid &g, const QVector<qreal> &aspects, const QVector<bool> &reacts,
                    int from, int count, qreal width, qreal top, qreal minH, qreal maxH)
{
    qreal sum = 0;
    bool anyStrip = false;
    for (int k = from; k < from + count; ++k) {
        sum += tileAspect(aspects.value(k));
        anyStrip = anyStrip || reacts.value(k);
    }
    const qreal room = width - kGap * (count - 1);
    const qreal h = qRound(qBound(minH, room / sum, maxH));
    qreal x = 0;
    for (int k = from; k < from + count; ++k) {
        const qreal share = room * tileAspect(aspects.value(k)) / sum;
        const qreal left = qRound(x);
        // The last tile takes what is left, so the row always ends exactly at the edge.
        const qreal right = (k == from + count - 1) ? width : qRound(x + share);
        g.tiles[k] = QRectF(left, top, right - left, h);
        if (reacts.value(k))
            g.strips[k] = QRectF(left, top + h + 2, right - left, 24);
        x += share + kGap;
    }
    return h + (anyStrip ? kStripH : 0);
}
} // namespace detail

// `aspects` are width / height (0 = not known yet), `reacts` whether each message has reactions;
// both one per item.
inline Grid layoutGrid(const QVector<qreal> &aspects, const QVector<bool> &reacts, qreal width)
{
    Grid g;
    const int n = int(aspects.size());
    if (n <= 0 || width <= 0)
        return g;
    g.tiles.resize(n);
    g.strips.resize(n);
    const qreal w = qRound(width);

    if (n == 3) {
        const qreal leftW = qRound((w - kGap) * 0.6);
        const qreal rightX = leftW + kGap;
        const qreal rightW = w - rightX;
        const qreal band = qRound(w * 0.66);
        const qreal sl = reacts.value(0) ? kStripH : 0;
        const qreal st = reacts.value(1) ? kStripH : 0;
        const qreal sb = reacts.value(2) ? kStripH : 0;
        g.tiles[0] = QRectF(0, 0, leftW, band - sl);
        if (sl > 0)
            g.strips[0] = QRectF(0, band - sl + 2, leftW, 24);
        const qreal th = qFloor((band - kGap - st - sb) / 2);
        g.tiles[1] = QRectF(rightX, 0, rightW, th);
        if (st > 0)
            g.strips[1] = QRectF(rightX, th + 2, rightW, 24);
        const qreal bottomTop = th + st + kGap;
        g.tiles[2] = QRectF(rightX, bottomTop, rightW, band - sb - bottomTop);
        if (sb > 0)
            g.strips[2] = QRectF(rightX, band - sb + 2, rightW, 24);
        g.height = band;
        return g;
    }

    if (n == 4) {
        const qreal cell = qRound((w - kGap) / 2);
        qreal top = 0;
        for (int row = 0; row < 2; ++row) {
            const int a = row * 2, b = a + 1;
            g.tiles[a] = QRectF(0, top, cell, cell);
            g.tiles[b] = QRectF(cell + kGap, top, w - cell - kGap, cell);
            if (reacts.value(a))
                g.strips[a] = QRectF(0, top + cell + 2, cell, 24);
            if (reacts.value(b))
                g.strips[b] = QRectF(cell + kGap, top + cell + 2, w - cell - kGap, 24);
            top += cell + ((reacts.value(a) || reacts.value(b)) ? kStripH : 0);
            if (row == 0)
                top += kGap;
        }
        g.height = top;
        return g;
    }

    if (n <= 2) {
        g.height = detail::layRow(g, aspects, reacts, 0, n, w, 0, w * 0.3, w * 0.7);
        return g;
    }

    qreal top = 0;
    int from = 0;
    const QVector<int> rows = rowSizes(n);
    for (int r = 0; r < rows.size(); ++r) {
        if (r > 0)
            top += kGap;
        top += detail::layRow(g, aspects, reacts, from, rows.at(r), w, top, w * 0.2, w * 0.6);
        from += rows.at(r);
    }
    g.height = top;
    return g;
}

} // namespace talq::album
