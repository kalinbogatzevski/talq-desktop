#include "core/MediaStreamSource.h"

#include <QCoreApplication>
#include <QDebug>
#include <QMutexLocker>
#include <QNetworkReply>
#include <QPointer>
#include <QTimer>
#include <QWaitCondition>

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

#include <gst/base/gstbasesrc.h>

namespace {
constexpr qint64 kBlock = 256 * 1024;
// A request runs this far ahead of the reading point (8 MB)...
constexpr qint64 kAhead = 32;
// ...and the next one is made when less than this is left of it, so the wait for its first
// byte is over before the video gets there.
constexpr qint64 kRefill = 16;
constexpr qint64 kTail = 2;
constexpr int kParallel = 4;
// Kept in memory (64 MB); the blocks furthest from the reading points go first.
constexpr int kKeepBlocks = 256;
// A dropped connection (roaming, a VPN coming back) is tried again this long; before anything
// was received the user is looking at a still card, so less.
constexpr qint64 kPatienceMs = 45'000;
constexpr qint64 kFirstPatienceMs = 15'000;
constexpr qint64 kRunway = 1024 * 1024;
}

struct MediaStreamSource::Shared
{
    mutable QMutex mutex;
    QWaitCondition arrived;
    bool flushing = false;             // the pipeline wants its thread back
    bool closed = false;               // no more bytes will come
    QPointer<MediaStreamSource> owner; // touched on the main thread only
    QHash<qint64, QByteArray> blocks;  // a block being received is here from its first byte
    qint64 size = -1;
    qint64 pos = 0;                    // where the pipeline reads next
    qint64 wanted = 0;                 // length it waits for at `pos`; 0 = it is not waiting
    QElapsedTimer waiting;
    // The last two places it read from, the newest first. Two, because a file whose sound
    // and picture are not interleaved is read at both, turn by turn.
    std::array<qint64, 2> heads{0, -1};

    qint64 blockLength(qint64 b) const
    { return size < 0 ? kBlock : std::min(kBlock, size - b * kBlock); }

    // Bytes here without a gap from `from` on, counted no further than `cap`.
    qint64 available(qint64 from, qint64 cap) const
    {
        qint64 n = 0;
        while (n < cap) {
            const qint64 at = from + n;
            const auto it = blocks.constFind(at / kBlock);
            if (it == blocks.constEnd()) break;
            const qint64 have = it->size() - at % kBlock;
            if (have <= 0) break;
            n += have;
            if (it->size() < blockLength(at / kBlock)) break;
        }
        return std::min(n, cap);
    }

    void noteHead(qint64 at)
    {
        for (int i = 0; i < 2; ++i) {
            if (heads[i] >= 0 && at >= heads[i] - 4 * kBlock && at <= heads[i] + 4 * kBlock) {
                if (i == 1) std::swap(heads[0], heads[1]);
                heads[0] = at;
                return;
            }
        }
        heads[1] = heads[0];
        heads[0] = at;
    }

    // The element's read, on GStreamer's thread: all of `len` bytes at `offset`, or (at the end of
    // the file) what there is.
    static GstFlowReturn read(const std::shared_ptr<Shared> &s, qint64 offset, qint64 len, GstBuffer **out)
    {
        QMutexLocker lock(&s->mutex);
        if (s->size >= 0) {
            if (offset >= s->size) return GST_FLOW_EOS;
            len = std::min(len, s->size - offset);
        }
        const bool moved = offset / kBlock != s->pos / kBlock;
        s->pos = offset;
        s->noteHead(offset);
        bool here = s->available(offset, len) >= len;
        if (!here) {
            s->wanted = len;
            s->waiting.start();
        }
        if (moved || !here) {
            // The reading point moved: look at what to fetch next.
            QMetaObject::invokeMethod(qApp, [s]() { if (s->owner) s->owner->pump(); }, Qt::QueuedConnection);
        }
        while (!here) {
            if (s->flushing || s->closed) {
                s->wanted = 0;
                return s->flushing ? GST_FLOW_FLUSHING : GST_FLOW_ERROR;
            }
            s->arrived.wait(&s->mutex);
            here = s->available(offset, len) >= len;
        }
        s->wanted = 0;
        GstBuffer *buf = gst_buffer_new_allocate(nullptr, gsize(len), nullptr);
        for (qint64 done = 0; done < len; ) {
            const qint64 at = offset + done;
            const QByteArray &b = *s->blocks.constFind(at / kBlock);
            const qint64 n = std::min(len - done, b.size() - at % kBlock);
            gst_buffer_fill(buf, gsize(done), b.constData() + at % kBlock, gsize(n));
            done += n;
        }
        GST_BUFFER_OFFSET(buf) = guint64(offset);
        GST_BUFFER_OFFSET_END(buf) = guint64(offset + len);
        s->pos = offset + len;
        *out = buf;
        return GST_FLOW_OK;
    }
};

// ─── The source element ─────────────────────────────

struct TalqStreamSrc {
    GstBaseSrc parent;
    std::shared_ptr<MediaStreamSource::Shared> *stream;   // set once, before it starts
};
struct TalqStreamSrcClass { GstBaseSrcClass parent; };

static void talq_stream_src_uri_handler_init(gpointer iface, gpointer);
G_DEFINE_TYPE_WITH_CODE(TalqStreamSrc, talq_stream_src, GST_TYPE_BASE_SRC,
                        G_IMPLEMENT_INTERFACE(GST_TYPE_URI_HANDLER, talq_stream_src_uri_handler_init))

namespace {
const char kScheme[] = "talqstream";
const char kUri[] = "talqstream://video";

std::shared_ptr<MediaStreamSource::Shared> streamOf(gpointer src)
{
    auto *s = reinterpret_cast<TalqStreamSrc *>(src)->stream;
    return s ? *s : nullptr;
}

void setFlushing(gpointer src, bool flushing)
{
    if (const auto s = streamOf(src)) {
        QMutexLocker lock(&s->mutex);
        s->flushing = flushing;
        s->arrived.wakeAll();
    }
}
}

static void talq_stream_src_init(TalqStreamSrc *self)
{
    self->stream = nullptr;
    gst_base_src_set_format(&self->parent, GST_FORMAT_BYTES);
}

static void talq_stream_src_class_init(TalqStreamSrcClass *klass)
{
    static GstStaticPadTemplate pad =
        GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS_ANY);
    auto *element = GST_ELEMENT_CLASS(klass);
    gst_element_class_add_static_pad_template(element, &pad);
    gst_element_class_set_static_metadata(element, "TalQ server file", "Source/Network",
                                          "Reads a file on the server through TalQ", "TalQ");
    G_OBJECT_CLASS(klass)->finalize = [](GObject *object) {
        delete reinterpret_cast<TalqStreamSrc *>(object)->stream;
        G_OBJECT_CLASS(talq_stream_src_parent_class)->finalize(object);
    };
    auto *base = GST_BASE_SRC_CLASS(klass);
    base->is_seekable = [](GstBaseSrc *) -> gboolean { return TRUE; };
    base->get_size = [](GstBaseSrc *src, guint64 *size) -> gboolean {
        const auto s = streamOf(src);
        if (!s) return FALSE;
        QMutexLocker lock(&s->mutex);
        *size = guint64(s->size);
        return s->size >= 0;
    };
    base->unlock = [](GstBaseSrc *src) -> gboolean { setFlushing(src, true); return TRUE; };
    base->unlock_stop = [](GstBaseSrc *src) -> gboolean { setFlushing(src, false); return TRUE; };
    base->create = [](GstBaseSrc *src, guint64 offset, guint length, GstBuffer **buf) -> GstFlowReturn {
        const auto s = streamOf(src);
        return s ? MediaStreamSource::Shared::read(s, qint64(offset), qint64(length), buf) : GST_FLOW_ERROR;
    };
}

static void talq_stream_src_uri_handler_init(gpointer iface, gpointer)
{
    auto *handler = static_cast<GstURIHandlerInterface *>(iface);
    handler->get_type = [](GType) { return GST_URI_SRC; };
    handler->get_protocols = [](GType) -> const gchar *const * {
        static const gchar *const protocols[] = {kScheme, nullptr};
        return protocols;
    };
    handler->get_uri = [](GstURIHandler *) { return g_strdup(kUri); };
    handler->set_uri = [](GstURIHandler *, const gchar *, GError **) -> gboolean { return TRUE; };
}

const char *MediaStreamSource::uri()
{
    static const bool registered =
        gst_element_register(nullptr, "talqstreamsrc", GST_RANK_PRIMARY, talq_stream_src_get_type());
    Q_UNUSED(registered);
    return kUri;
}

void MediaStreamSource::attach(GstElement *src)
{
    if (!G_TYPE_CHECK_INSTANCE_TYPE(src, talq_stream_src_get_type())) return;
    auto *self = reinterpret_cast<TalqStreamSrc *>(src);
    if (!self->stream) self->stream = new std::shared_ptr<Shared>(m_shared);
}

MediaStreamSource::MediaStreamSource(Fetch fetch, QObject *parent)
    : QObject(parent), m_fetch(std::move(fetch)), m_shared(std::make_shared<Shared>())
{
    m_shared->owner = this;
}

MediaStreamSource::~MediaStreamSource()
{
    const auto replies = m_flights.keys();
    for (QNetworkReply *reply : replies) drop(reply);
    // A read still waiting ends; the element may outlive this object for a moment.
    QMutexLocker lock(&m_shared->mutex);
    m_shared->closed = true;
    m_shared->arrived.wakeAll();
}

void MediaStreamSource::start(qint64 sizeHint)
{
    // The hint only says what to ask for first: what counts as the size is the server's word.
    m_silent.start();
    const qint64 last = sizeHint > 0 ? (sizeHint - 1) / kBlock : 0;
    const bool tail = last > kTail;
    request(0, std::min(kAhead - 1, tail ? last - kTail : last));
    if (tail) request(last - kTail + 1, last, true);
}

qint64 MediaStreamSource::size() const
{
    QMutexLocker lock(&m_shared->mutex);
    return m_shared->size;
}

QByteArray MediaStreamSource::containerCaps() const
{
    QMutexLocker lock(&m_shared->mutex);
    const QByteArray head = m_shared->blocks.value(0).left(64);
    if (head.mid(4, 4) == "ftyp") return "video/quicktime";
    if (head.startsWith(QByteArray::fromHex("1a45dfa3")))
        return head.contains("webm") ? "video/webm" : "video/x-matroska";
    return {};
}

bool MediaStreamSource::starvedFor(int ms) const
{
    QMutexLocker lock(&m_shared->mutex);
    return m_shared->wanted > 0 && m_shared->waiting.elapsed() >= ms;
}

bool MediaStreamSource::hasRunway() const
{
    QMutexLocker lock(&m_shared->mutex);
    const Shared &s = *m_shared;
    const qint64 need = s.size >= 0 ? std::min(kRunway, s.size - s.pos) : kRunway;
    return s.available(s.pos, need) >= need;
}

double MediaStreamSource::bufferedFraction() const
{
    QMutexLocker lock(&m_shared->mutex);
    const Shared &s = *m_shared;
    if (s.size <= 0) return 0.0;
    const qint64 left = std::max<qint64>(0, s.size - s.pos);
    return std::min(1.0, double(s.pos + s.available(s.pos, left)) / double(s.size));
}

void MediaStreamSource::pump()
{
    if (m_failed || !m_ready || m_retrying) return;
    struct Span { qint64 first, last; };
    QList<Span> ask;
    QList<QNetworkReply *> useless;
    {
        QMutexLocker lock(&m_shared->mutex);
        const Shared &s = *m_shared;
        const qint64 lastBlock = (s.size - 1) / kBlock;
        const auto whole = [&s](qint64 b) {
            const auto it = s.blocks.constFind(b);
            return it != s.blocks.constEnd() && it->size() >= s.blockLength(b);
        };
        for (const qint64 head : s.heads) {
            if (head < 0) continue;
            const qint64 from = head / kBlock;
            // The first block missing from here on, and whether a request is about to fill it.
            // A single read may be longer than that (the index of an hours-long recording).
            const qint64 until = std::max(from + kRefill, head == s.heads[0] && s.wanted > 0
                                          ? (s.pos + s.wanted - 1) / kBlock + 1 : 0);
            qint64 gap = from;
            while (gap <= lastBlock && gap < until && whole(gap)) ++gap;
            if (gap > lastBlock || gap >= until) continue;
            const bool coming = std::any_of(m_flights.cbegin(), m_flights.cend(), [gap](const Flight &f) {
                return f.next <= gap && gap <= f.last && gap - f.next <= 4;
            }) || std::any_of(ask.cbegin(), ask.cend(), [gap](const Span &a) {
                return a.first <= gap && gap <= a.last && gap - a.first <= 4;
            });
            if (coming) continue;
            qint64 end = gap;
            while (end < lastBlock && end - gap + 1 < kAhead && !whole(end + 1)) ++end;
            // No block is ever filled by two requests.
            for (const Flight &f : std::as_const(m_flights))
                if (f.next > gap) end = std::min(end, f.next - 1);
            for (const Span &a : std::as_const(ask))
                if (a.first > gap) end = std::min(end, a.first - 1);
            ask.append({gap, end});
        }
        // What nobody will read soon (a jump leaves such requests behind).
        for (const Flight &f : std::as_const(m_flights)) {
            const bool read = f.tail || std::any_of(s.heads.cbegin(), s.heads.cend(), [&f](qint64 head) {
                const qint64 from = head / kBlock;
                return head >= 0 && f.last >= from && f.next <= from + kAhead + 4;
            }) || (s.wanted > 0 && f.next * kBlock < s.pos + s.wanted && f.last >= s.pos / kBlock);
            // Another is asked for where this one would get to only much later.
            const bool overtaken = std::any_of(ask.cbegin(), ask.cend(), [&f](const Span &a) {
                return a.first >= f.next && a.first <= f.last;
            });
            if (!read || overtaken) useless.append(f.reply);
        }
    }
    for (QNetworkReply *reply : std::as_const(useless)) drop(reply);
    for (const Span &a : std::as_const(ask))
        if (m_flights.size() < kParallel) request(a.first, a.last);
    evict();
}

void MediaStreamSource::drop(QNetworkReply *reply)
{
    m_flights.remove(reply);
    reply->disconnect(this);
    reply->abort();
    reply->deleteLater();
}

void MediaStreamSource::request(qint64 first, qint64 last, bool tail)
{
    qint64 size = -1;
    {
        QMutexLocker lock(&m_shared->mutex);
        size = m_shared->size;
        const auto it = m_shared->blocks.constFind(first);
        if (it != m_shared->blocks.constEnd() && it->size() < m_shared->blockLength(first))
            m_shared->blocks.remove(first);  // a part of it left by a dropped request
    }
    const qint64 lastByte = (last + 1) * kBlock - 1;
    QNetworkReply *reply = m_fetch(first * kBlock, size > 0 ? std::min(lastByte, size - 1) : lastByte);
    if (!reply) {
        fail(QStringLiteral("no request"));
        return;
    }
    m_flights.insert(reply, {reply, first, last, false, tail});
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() { onData(reply); });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() { onFinished(reply); });
}

// 206 with the part asked for. Anything else (a server or a proxy that sends the whole file)
// would put the wrong bytes at this offset.
bool MediaStreamSource::checkHeaders(const Flight &f)
{
    if (f.reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 206) return false;
    // "bytes 0-1048575/5657796"
    const QByteArray range = f.reply->rawHeader("Content-Range").trimmed();
    const qsizetype dash = range.indexOf('-'), slash = range.indexOf('/');
    if (!range.startsWith("bytes ") || dash < 0 || slash < dash) return false;
    bool okFirst = false, okSize = false;
    const qint64 first = range.mid(6, dash - 6).trimmed().toLongLong(&okFirst);
    const qint64 size = range.mid(slash + 1).trimmed().toLongLong(&okSize);
    if (!okFirst || !okSize || first != f.next * kBlock || size <= 0) return false;
    QMutexLocker lock(&m_shared->mutex);
    if (m_shared->size < 0) m_shared->size = size;
    return m_shared->size == size;       // else the file was replaced while it played
}

void MediaStreamSource::onData(QNetworkReply *reply)
{
    const auto it = m_flights.find(reply);
    if (it == m_flights.end()) return;
    if (!it->checked) {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 0 || status >= 400) return;   // no answer or a refusal: onFinished tells it
        if (!checkHeaders(*it)) {
            fail(QStringLiteral("the server does not send parts of this file (HTTP %1)").arg(status));
            return;
        }
        it->checked = true;
    }
    const QByteArray data = reply->readAll();
    if (data.isEmpty()) return;
    m_tries = 0;
    m_silent.start();
    {
        QMutexLocker lock(&m_shared->mutex);
        Shared &s = *m_shared;
        for (qsizetype done = 0; done < data.size() && it->next <= it->last; ) {
            const qint64 want = s.blockLength(it->next);
            QByteArray &b = s.blocks[it->next];
            if (b.isEmpty()) b.reserve(want);
            const qint64 n = std::min<qint64>(want - b.size(), data.size() - done);
            b.append(data.constData() + done, n);
            done += n;
            if (b.size() >= want) {
                ++it->next;
                // The next block starts here, whatever a dropped request left in it.
                if (it->next <= it->last) s.blocks.remove(it->next);
            }
        }
        s.arrived.wakeAll();
    }
    if (!m_ready && !it->tail) {         // the start, which says what kind of file it is
        m_ready = true;
        emit ready();
        pump();
    }
}

void MediaStreamSource::onFinished(QNetworkReply *reply)
{
    if (!m_flights.contains(reply)) return;
    onData(reply);
    if (m_failed || !m_flights.contains(reply)) return;
    const Flight f = m_flights.take(reply);
    reply->deleteLater();
    if (reply->error() == QNetworkReply::NoError) {
        pump();
        return;
    }
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (f.tail) {                        // only a head start: asked for again when it is read
        pump();
        return;
    }
    const bool refused = status >= 400 && status < 500;
    if (refused || m_silent.elapsed() > (m_ready ? kPatienceMs : kFirstPatienceMs)) {
        // Not errorString(): it spells out the address, the user and the file's name.
        fail(QStringLiteral("HTTP %1, network error %2").arg(status).arg(int(reply->error())), !refused);
        return;
    }
    if (m_retrying) return;
    m_retrying = true;
    QTimer::singleShot(std::min(400 * ++m_tries, 4000), this, [this]() {
        m_retrying = false;
        if (m_ready) pump();
        else if (!m_failed) request(0, 0);
    });
}

void MediaStreamSource::evict()
{
    QMutexLocker lock(&m_shared->mutex);
    Shared &s = *m_shared;
    const qint64 last = s.size > 0 ? (s.size - 1) / kBlock : 0;
    while (s.blocks.size() > kKeepBlocks) {
        qint64 worst = -1, worstDistance = -1;
        for (auto it = s.blocks.constBegin(); it != s.blocks.constEnd(); ++it) {
            if (it.key() == 0 || it.key() == last) continue;
            qint64 distance = std::numeric_limits<qint64>::max();
            if (s.wanted > 0 && it.key() >= s.pos / kBlock && it.key() <= (s.pos + s.wanted) / kBlock) distance = 0;
            for (const qint64 head : s.heads)
                if (head >= 0) distance = std::min(distance, qAbs(it.key() - head / kBlock));
            if (distance > worstDistance) { worst = it.key(); worstDistance = distance; }
        }
        if (worst < 0 || worstDistance <= kAhead + 4) break;
        s.blocks.remove(worst);
    }
}

void MediaStreamSource::fail(const QString &reason, bool network)
{
    if (m_failed) return;
    m_failed = true;
    qInfo() << "Video stream:" << reason;
    emit failed(reason, network);
}
