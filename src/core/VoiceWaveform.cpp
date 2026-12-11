#include "core/VoiceWaveform.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QPointer>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimer>
#include <QtEndian>
#include <cmath>

#include <gst/gst.h>
#include <gst/app/gstappsink.h>

namespace {
// The decode format: one channel at 8 kHz is plenty to see loudness, and keeps
// the samples a 15-minute message produces small.
constexpr int kRate = 8000;
// Loudness is taken per 50 ms window; the windows are reduced to the bars at
// the end, so the duration does not have to be known up front.
constexpr int kWindowSamples = kRate / 20;
// A decode that has not finished by then is given up (a damaged file can stall
// a demuxer without ever posting an error).
constexpr qint64 kDecodeDeadlineMs = 60'000;
// A queued automatic request whose card has not been painted for this long
// has left the screen, and leaves the queue.
constexpr qint64 kStaleObserveMs = 1500;
// The disk record: a version, the duration, then one byte per bar.
constexpr quint32 kFileVersion = 1;
constexpr int kFileSize = 4 + 8 + VoiceWaveform::kBars;

QString cacheDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
        + QStringLiteral("/waveforms");
}

// decodebin offers its pads once it knows the stream: link the first audio one.
void onPadAdded(GstElement *, GstPad *pad, gpointer data)
{
    auto *convert = static_cast<GstElement *>(data);
    GstPad *sinkPad = gst_element_get_static_pad(convert, "sink");
    if (!sinkPad)
        return;
    if (!gst_pad_is_linked(sinkPad)) {
        GstCaps *caps = gst_pad_get_current_caps(pad);
        if (!caps)
            caps = gst_pad_query_caps(pad, nullptr);
        bool audio = false;
        if (caps && gst_caps_get_size(caps) > 0) {
            const gchar *name = gst_structure_get_name(gst_caps_get_structure(caps, 0));
            audio = name && g_str_has_prefix(name, "audio/");
        }
        if (caps)
            gst_caps_unref(caps);
        if (audio)
            gst_pad_link(pad, sinkPad);
    }
    gst_object_unref(sinkPad);
}
}

VoiceWaveform::VoiceWaveform(QObject *parent)
    : QObject(parent)
    , m_cancel(std::make_shared<std::atomic_bool>(false))
{
    m_clock.start();
    m_pool = new QThreadPool(this);
    m_pool->setMaxThreadCount(1);
}

VoiceWaveform::~VoiceWaveform()
{
    // The pool's destructor waits for a running decode: tell it to stop first.
    m_cancel->store(true);
    m_pool->waitForDone();
}

QString VoiceWaveform::keyFor(int fileId, const QString &etag)
{
    return QString::number(fileId) + QLatin1Char(':') + etag;
}

VoiceWaveform::Shape VoiceWaveform::shape(int fileId, const QString &etag) const
{
    return m_shapes.value(keyFor(fileId, etag));
}

void VoiceWaveform::observe(const File &file)
{
    // Only files whose size is known and small: anything else waits for a play.
    if (file.fileId <= 0 || file.size <= 0 || file.size > kAutoLimit)
        return;
    enqueue(file, kAutoLimit, false);
}

void VoiceWaveform::request(const File &file, bool voiceMessage)
{
    if (file.fileId <= 0)
        return;
    const qint64 limit = voiceMessage ? kPlayedLimit : kAutoLimit;
    if (file.size > limit)
        return;
    // The user's own action may try a file again that failed earlier.
    m_failed.remove(keyFor(file.fileId, file.etag));
    enqueue(file, limit, true);
}

void VoiceWaveform::enqueue(const File &file, qint64 limit, bool userAsked)
{
    const QString key = keyFor(file.fileId, file.etag);
    if (m_shapes.contains(key) || m_failed.contains(key))
        return;
    const qint64 now = m_clock.elapsed();
    if (m_busy.contains(key)) {
        // Already waiting: note that its card is still on screen, and let a
        // play lift the limit and keep it in the queue.
        for (Job &job : m_queue) {
            if (job.key != key)
                continue;
            job.seenMs = now;
            if (userAsked) {
                job.userAsked = true;
                job.limit = qMax(job.limit, limit);
            }
        }
        return;
    }
    if (!userAsked && m_queue.size() >= kMaxQueued)
        return;
    Job job;
    job.file = file;
    job.key = key;
    job.limit = limit;
    job.userAsked = userAsked;
    job.seenMs = now;
    m_queue.append(job);
    m_busy.insert(key);
    schedulePump();
}

void VoiceWaveform::schedulePump()
{
    if (m_pumpScheduled)
        return;
    m_pumpScheduled = true;
    // From the event loop, never from the paint that observed the card.
    QTimer::singleShot(0, this, [this]() {
        m_pumpScheduled = false;
        pump();
    });
}

void VoiceWaveform::pump()
{
    const qint64 now = m_clock.elapsed();
    // A shape already on disk never waits for a download turn.
    for (int i = 0; i < m_queue.size();) {
        Shape stored;
        if (readCached(m_queue.at(i).key, &stored)) {
            const Job job = m_queue.takeAt(i);
            m_busy.remove(job.key);
            m_shapes.insert(job.key, stored);
            emit shapeReady(job.file.fileId);
            continue;
        }
        // Scrolled away before its turn came.
        if (!m_queue.at(i).userAsked && now - m_queue.at(i).seenMs > kStaleObserveMs) {
            m_busy.remove(m_queue.at(i).key);
            m_queue.removeAt(i);
            continue;
        }
        ++i;
    }
    if (!m_fetcher)
        return;
    while (m_downloads < kDownloads && !m_queue.isEmpty()) {
        // The user's request first, then the card painted most recently.
        int pick = 0;
        for (int i = 1; i < m_queue.size(); ++i) {
            const Job &a = m_queue.at(i), &b = m_queue.at(pick);
            if ((a.userAsked && !b.userAsked)
                || (a.userAsked == b.userAsked && a.seenMs > b.seenMs))
                pick = i;
        }
        const Job job = m_queue.takeAt(pick);
        ++m_downloads;
        const QPointer<VoiceWaveform> self(this);
        const int gen = m_generation;
        const QString key = job.key;
        const int fileId = job.file.fileId;
        m_fetcher(fileId, job.file.name, job.limit, [self, gen, key, fileId](const QString &path) {
            if (!self || gen != self->m_generation)
                return;                        // cleared meanwhile: keeps nothing
            --self->m_downloads;
            if (path.isEmpty()) {
                self->m_failed.insert(key);
                self->m_busy.remove(key);
            } else {
                self->m_decodeQueue.append({key, fileId, path});
                self->startDecode();
            }
            self->schedulePump();
        });
    }
}

void VoiceWaveform::startDecode()
{
    if (m_decoding || m_decodeQueue.isEmpty())
        return;
    m_decoding = true;
    const Decode d = m_decodeQueue.takeFirst();
    const QPointer<VoiceWaveform> self(this);
    const int gen = m_generation;
    const std::shared_ptr<std::atomic_bool> cancel = m_cancel;
    m_pool->start([self, gen, cancel, d]() {
        const Shape shape = decodeFile(d.path, cancel);
        // Back to the GUI thread. The QPointer is only read there.
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, gen, d, shape]() {
            if (!self || gen != self->m_generation)
                return;
            self->m_decoding = false;
            self->finish(d.key, d.fileId, shape);
            self->startDecode();
        }, Qt::QueuedConnection);
    });
}

void VoiceWaveform::finish(const QString &key, int fileId, const Shape &shape)
{
    m_busy.remove(key);
    if (!shape.isValid()) {
        // The card keeps its plain track; a play may ask again.
        m_failed.insert(key);
        return;
    }
    m_shapes.insert(key, shape);
    writeCached(key, shape);
    emit shapeReady(fileId);
}

void VoiceWaveform::clear()
{
    ++m_generation;
    // A decode running now stops early, and its result is ignored.
    m_cancel->store(true);
    m_cancel = std::make_shared<std::atomic_bool>(false);
    m_shapes.clear();
    m_failed.clear();
    m_queue.clear();
    m_busy.clear();
    m_decodeQueue.clear();
    m_downloads = 0;
    m_decoding = false;
    QDir(cacheDir()).removeRecursively();
}

QString VoiceWaveform::cachePath(const QString &key) const
{
    // Hashed: the etag is the server's text and must not become a path.
    const QByteArray hash = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex();
    return cacheDir() + QLatin1Char('/') + QString::fromLatin1(hash);
}

bool VoiceWaveform::readCached(const QString &key, Shape *out) const
{
    QFile f(cachePath(key));
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray data = f.read(kFileSize + 1);
    if (data.size() != kFileSize)
        return false;
    const auto *p = reinterpret_cast<const uchar *>(data.constData());
    if (qFromBigEndian<quint32>(p) != kFileVersion)
        return false;
    Shape s;
    s.durationMs = qint64(qFromBigEndian<quint64>(p + 4));
    s.bars.resize(kBars);
    for (int i = 0; i < kBars; ++i)
        s.bars[i] = float(p[12 + i]) / 255.0f;
    *out = s;
    return true;
}

void VoiceWaveform::writeCached(const QString &key, const Shape &shape) const
{
    if (!QDir().mkpath(cacheDir()))
        return;
    QByteArray data(kFileSize, '\0');
    auto *p = reinterpret_cast<uchar *>(data.data());
    qToBigEndian<quint32>(kFileVersion, p);
    qToBigEndian<quint64>(quint64(qMax<qint64>(0, shape.durationMs)), p + 4);
    for (int i = 0; i < kBars; ++i)
        p[12 + i] = uchar(qBound(0, qRound(shape.bars.at(i) * 255.0f), 255));
    QSaveFile f(cachePath(key));
    if (f.open(QIODevice::WriteOnly) && f.write(data) == data.size())
        f.commit();
}

QVector<float> VoiceWaveform::barsFromPeaks(const QVector<float> &peaks)
{
    const int n = int(peaks.size());
    if (n == 0)
        return {};
    QVector<float> raw(kBars, 0.0f);
    for (int b = 0; b < kBars; ++b) {
        const int from = int(qint64(b) * n / kBars);
        const int to = qMax(from + 1, int(qint64(b + 1) * n / kBars));   // fewer windows than bars: repeat
        float peak = 0.0f;
        for (int i = from; i < to && i < n; ++i)
            peak = qMax(peak, peaks.at(i));
        raw[b] = peak;
    }
    float top = 0.001f;
    for (float v : raw)
        top = qMax(top, v);
    // Android's curve (VoiceWaveform.kt): quiet speech still shows, the loudest
    // window reaches the top, nothing drops below a visible stub.
    QVector<float> bars(kBars);
    for (int b = 0; b < kBars; ++b) {
        const float v = std::log(1.0f + 32.0f * raw.at(b) / top) / std::log(33.0f);
        bars[b] = qBound(0.08f, v, 1.0f);
    }
    return bars;
}

VoiceWaveform::Shape VoiceWaveform::decodeFile(const QString &path,
                                               const std::shared_ptr<std::atomic_bool> &cancel)
{
    if (!gst_is_initialized())
        return {};
    GstElement *pipeline = gst_pipeline_new(nullptr);
    GstElement *src = gst_element_factory_make("filesrc", nullptr);
    GstElement *decode = gst_element_factory_make("decodebin", nullptr);
    GstElement *convert = gst_element_factory_make("audioconvert", nullptr);
    GstElement *resample = gst_element_factory_make("audioresample", nullptr);
    GstElement *sink = gst_element_factory_make("appsink", nullptr);
    if (!pipeline || !src || !decode || !convert || !resample || !sink) {
        for (GstElement *e : {pipeline, src, decode, convert, resample, sink}) {
            if (e)
                gst_object_unref(e);
        }
        return {};
    }
    // The path as a property, never inside a launch string: a Windows path's
    // backslashes and spaces would be parsed there.
    const QByteArray location = QDir::toNativeSeparators(path).toUtf8();
    g_object_set(src, "location", location.constData(), nullptr);
    GstCaps *caps = gst_caps_new_simple("audio/x-raw",
                                        "format", G_TYPE_STRING, "S16LE",
                                        "channels", G_TYPE_INT, 1,
                                        "rate", G_TYPE_INT, kRate, nullptr);
    // sync=false: as fast as the decoder goes, not in real time.
    g_object_set(sink, "caps", caps, "sync", FALSE, nullptr);
    gst_caps_unref(caps);
    gst_bin_add_many(GST_BIN(pipeline), src, decode, convert, resample, sink, nullptr);
    if (!gst_element_link(src, decode) || !gst_element_link_many(convert, resample, sink, nullptr)) {
        gst_object_unref(pipeline);
        return {};
    }
    g_signal_connect(decode, "pad-added", G_CALLBACK(onPadAdded), convert);

    Shape result;
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        return {};
    }

    GstBus *bus = gst_element_get_bus(pipeline);
    QVector<float> windows;
    float windowPeak = 0.0f;
    int inWindow = 0;
    qint64 samples = 0;
    bool ended = false;
    QElapsedTimer clock;
    clock.start();
    while (!(cancel && cancel->load()) && clock.elapsed() < kDecodeDeadlineMs) {
        if (GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 200 * GST_MSECOND)) {
            GstBuffer *buffer = gst_sample_get_buffer(sample);
            GstMapInfo map;
            if (buffer && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                const gsize count = map.size / 2;
                for (gsize i = 0; i < count; ++i) {
                    const qint16 v = qFromLittleEndian<qint16>(map.data + 2 * i);
                    windowPeak = qMax(windowPeak, float(qAbs(int(v))) / 32768.0f);
                    if (++inWindow == kWindowSamples) {
                        windows.append(windowPeak);
                        windowPeak = 0.0f;
                        inWindow = 0;
                    }
                }
                samples += qint64(count);
                gst_buffer_unmap(buffer, &map);
            }
            gst_sample_unref(sample);
            continue;
        }
        if (gst_app_sink_is_eos(GST_APP_SINK(sink))) {
            ended = true;
            break;
        }
        if (GstMessage *msg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR)) {
            gst_message_unref(msg);
            break;
        }
    }
    gst_object_unref(bus);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);

    if (!ended || samples <= 0)
        return {};
    if (inWindow > 0)
        windows.append(windowPeak);
    result.durationMs = samples * 1000 / kRate;
    result.bars = barsFromPeaks(windows);
    return result;
}
