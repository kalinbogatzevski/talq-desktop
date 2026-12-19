#include "core/VideoPlayer.h"

#include <QCoreApplication>
#include <QDebug>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QSettings>

#include <utility>

#include <gst/app/gstappsink.h>
#include <gst/video/video.h>

namespace {
constexpr int kTickMs = 50;
// How long the pipeline may wait for bytes before the clock is stopped for it. The decoded
// part still plays meanwhile; past it the picture would fall behind and skip.
constexpr int kStarvedMs = 250;
const char kVolumeKey[] = "video/volume";
const char kMutedKey[] = "video/muted";

QSettings appSettings() { return QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ")); }
}

// The newest decoded picture, handed from GStreamer's thread to ours. One slot: a picture
// nobody had time to paint is replaced, never queued (a queue of 1080p frames is how a busy
// main thread once ran out of memory).
struct VideoPlayer::FrameBox
{
    QMutex mutex;
    QImage image;
    bool posted = false;
    QPointer<VideoPlayer> owner;

    static GstFlowReturn take(const std::shared_ptr<FrameBox> &box, GstSample *sample)
    {
        if (!sample) return GST_FLOW_EOS;
        GstVideoInfo info;
        GstCaps *caps = gst_sample_get_caps(sample);
        GstVideoFrame f;
        if (caps && gst_video_info_from_caps(&info, caps)
            && gst_video_frame_map(&f, &info, gst_sample_get_buffer(sample), GST_MAP_READ)) {
            const QImage copy = QImage(static_cast<const uchar *>(GST_VIDEO_FRAME_PLANE_DATA(&f, 0)),
                                       GST_VIDEO_FRAME_WIDTH(&f), GST_VIDEO_FRAME_HEIGHT(&f),
                                       GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0), QImage::Format_RGB32).copy();
            gst_video_frame_unmap(&f);
            QMutexLocker lock(&box->mutex);
            box->image = copy;
            if (!box->posted) {
                box->posted = true;
                QMetaObject::invokeMethod(qApp, [box]() {
                    QImage image;
                    {
                        QMutexLocker inner(&box->mutex);
                        box->posted = false;
                        image = std::exchange(box->image, {});
                    }
                    if (!box->owner || image.isNull()) return;
                    box->owner->m_frame = image;
                    emit box->owner->frameChanged();
                }, Qt::QueuedConnection);
            }
        }
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }
};

VideoPlayer::VideoPlayer(QObject *parent) : QObject(parent)
{
    m_timer.setInterval(kTickMs);
    connect(&m_timer, &QTimer::timeout, this, &VideoPlayer::tick);
    const QSettings s = appSettings();
    m_volume = qBound(0.0, s.value(QLatin1String(kVolumeKey), 1.0).toDouble(), 1.0);
    m_muted = s.value(QLatin1String(kMutedKey), false).toBool();
}

VideoPlayer::~VideoPlayer() { teardown(); }

void VideoPlayer::open(int fileId, const QString &fileName, qint64 fileSize, MediaStreamSource::Fetch fetch)
{
    teardown();
    m_fileId = fileId;
    m_fileName = fileName;
    m_wantPlay = !m_mayPlay || m_mayPlay();
    m_source = std::make_unique<MediaStreamSource>(std::move(fetch));
    connect(m_source.get(), &MediaStreamSource::ready, this, &VideoPlayer::build, Qt::QueuedConnection);
    // Queued: fail() deletes the source, which is still in the middle of saying it.
    connect(m_source.get(), &MediaStreamSource::failed, this, &VideoPlayer::fail, Qt::QueuedConnection);
    setState(State::Loading);
    m_source->start(fileSize);
}

void VideoPlayer::build()
{
    if (!m_source || m_pipeline) return;
    m_pipeline = gst_element_factory_make("playbin", "talq-video");
    GError *err = nullptr;
    // Made no larger than they are shown (m_capsFilter), so a 4K video in a chat bubble
    // costs a bubble's worth of pixels.
    GstElement *sink = gst_parse_bin_from_description(
        "videoconvertscale n-threads=2 ! capsfilter name=size ! "
        "appsink name=out max-buffers=1 drop=true sync=true emit-signals=true",
        TRUE, &err);
    if (err) g_error_free(err);
    if (!m_pipeline || !sink) {
        if (sink) gst_object_unref(gst_object_ref_sink(sink));
        fail(QStringLiteral("playbin or videoconvertscale is missing"));
        return;
    }
    m_capsFilter = gst_bin_get_by_name(GST_BIN(sink), "size");
    gst_object_unref(m_capsFilter);       // the bin keeps it
    applyCaps();

    m_box = std::make_shared<FrameBox>();
    m_box->owner = this;
    GstElement *out = gst_bin_get_by_name(GST_BIN(sink), "out");
    const auto dropBox = [](gpointer p, GClosure *) { delete static_cast<std::shared_ptr<FrameBox> *>(p); };
    g_signal_connect_data(out, "new-sample", G_CALLBACK(&VideoPlayer::newSample),
                          new std::shared_ptr<FrameBox>(m_box), dropBox, GConnectFlags(0));
    g_signal_connect_data(out, "new-preroll", G_CALLBACK(&VideoPlayer::newPreroll),
                          new std::shared_ptr<FrameBox>(m_box), dropBox, GConnectFlags(0));
    gst_object_unref(out);

    g_object_set(m_pipeline, "uri", MediaStreamSource::uri(), "video-sink", sink,
                 "volume", m_volume, "mute", gboolean(m_muted), nullptr);
    // Picture and sound only: a subtitle track would pull in a renderer we do not ship.
    gst_util_set_object_arg(G_OBJECT(m_pipeline), "flags", "video+audio+soft-volume");
    g_signal_connect(m_pipeline, "source-setup", G_CALLBACK(&VideoPlayer::sourceSetup), m_source.get());

    // Told, not guessed: GStreamer's guess reads in the middle of the file too, and over a
    // network each such look costs a request and its wait.
    const QByteArray container = m_source->containerCaps();
    if (GstCaps *caps = container.isEmpty() ? nullptr : gst_caps_from_string(container.constData()))
        g_signal_connect_data(m_pipeline, "element-setup", G_CALLBACK(&VideoPlayer::elementSetup), caps,
                              [](gpointer p, GClosure *) { gst_caps_unref(static_cast<GstCaps *>(p)); },
                              GConnectFlags(0));

    if (gst_element_set_state(m_pipeline, GST_STATE_PAUSED) == GST_STATE_CHANGE_FAILURE) {
        fail(QStringLiteral("the pipeline did not start"));
        return;
    }
    m_timer.start();
}

void VideoPlayer::elementSetup(GstElement *, GstElement *element, gpointer caps)
{
    GstElementFactory *f = gst_element_get_factory(element);
    if (f && g_strcmp0(GST_OBJECT_NAME(f), "typefind") == 0)
        g_object_set(element, "force-caps", caps, nullptr);
}

void VideoPlayer::sourceSetup(GstElement *, GstElement *source, gpointer stream)
{
    static_cast<MediaStreamSource *>(stream)->attach(source);
}

GstFlowReturn VideoPlayer::newSample(GstElement *sink, gpointer box)
{
    return FrameBox::take(*static_cast<std::shared_ptr<FrameBox> *>(box),
                          gst_app_sink_pull_sample(GST_APP_SINK(sink)));
}

GstFlowReturn VideoPlayer::newPreroll(GstElement *sink, gpointer box)
{
    return FrameBox::take(*static_cast<std::shared_ptr<FrameBox> *>(box),
                          gst_app_sink_pull_preroll(GST_APP_SINK(sink)));
}

void VideoPlayer::setState(State s)
{
    m_state = s;
    m_awake.update(m_wantPlay && (s == State::Playing || s == State::Loading));
    emit changed();
}

// PLAYING when the user wants it and there are bytes to play, else PAUSED.
void VideoPlayer::applyTarget()
{
    if (!m_pipeline) return;
    gst_element_set_state(m_pipeline, m_wantPlay && !m_rebuffering && m_state != State::Loading
                                          ? GST_STATE_PLAYING : GST_STATE_PAUSED);
}

void VideoPlayer::play()
{
    if (m_state == State::Idle || (m_mayPlay && !m_mayPlay())) return;
    m_wantPlay = true;
    if (m_state == State::Ended) {
        // Not through seekFraction(): a file that does not say how long it is can start over too.
        m_positionMs = 0;
        m_nextSeek = -1.0;
        m_seeking = seekToMs(0, true);
        m_state = State::Playing;
    }
    setState(m_state == State::Loading ? State::Loading : State::Playing);
    applyTarget();
}

void VideoPlayer::pause()
{
    if (m_state == State::Idle || m_state == State::Ended) return;
    m_wantPlay = false;
    setState(m_state == State::Loading ? State::Loading : State::Paused);
    applyTarget();
}

void VideoPlayer::togglePause() { m_wantPlay && m_state != State::Ended ? pause() : play(); }

void VideoPlayer::stop()
{
    if (m_state == State::Idle) return;
    teardown();
    emit frameChanged();
    emit changed();
}

void VideoPlayer::seekBy(qint64 ms)
{
    if (m_durationMs > 0)
        seekFraction(qBound(0.0, double(m_positionMs + ms) / double(m_durationMs), 1.0));
}

void VideoPlayer::seekFraction(double fraction, bool final)
{
    if (m_state == State::Idle) return;
    fraction = qBound(0.0, fraction, 1.0);
    // A drag waits for its last jump to land; the place the user let go at cuts in.
    if ((m_seeking && !final) || m_durationMs <= 0 || !m_pipeline || m_state == State::Loading) {
        m_nextSeek = fraction;
        m_nextSeekFinal = final;
        if (m_durationMs > 0) m_positionMs = qint64(fraction * double(m_durationMs));
        emit changed();
        return;
    }
    if (m_state == State::Ended) {
        // Back from the end: it plays on from there.
        m_wantPlay = !m_mayPlay || m_mayPlay();
        setState(m_wantPlay ? State::Playing : State::Paused);
        applyTarget();
    }
    // The very end has no picture to stop at.
    const qint64 at = qMin(qint64(fraction * double(m_durationMs)), qMax<qint64>(0, m_durationMs - 100));
    m_nextSeek = -1.0;
    if (seekToMs(at, final)) {
        m_seeking = true;
        m_positionMs = at;
    }
    emit changed();
}

bool VideoPlayer::seekToMs(qint64 ms, bool accurate)
{
    return gst_element_seek_simple(
        m_pipeline, GST_FORMAT_TIME,
        GstSeekFlags(GST_SEEK_FLAG_FLUSH | (accurate ? GST_SEEK_FLAG_ACCURATE : GST_SEEK_FLAG_KEY_UNIT)),
        gint64(ms) * GST_MSECOND);
}

void VideoPlayer::setVolume(double volume)
{
    m_volume = qBound(0.0, volume, 1.0);
    if (m_volume > 0.0) m_muted = false;
    if (m_pipeline)
        g_object_set(m_pipeline, "volume", m_volume, "mute", gboolean(m_muted), nullptr);
    QSettings s = appSettings();
    s.setValue(QLatin1String(kVolumeKey), m_volume);
    s.setValue(QLatin1String(kMutedKey), m_muted);
    emit changed();
}

void VideoPlayer::setMuted(bool muted)
{
    m_muted = muted;
    if (m_pipeline) g_object_set(m_pipeline, "mute", gboolean(m_muted), nullptr);
    appSettings().setValue(QLatin1String(kMutedKey), m_muted);
    emit changed();
}

void VideoPlayer::setShownSize(const QSize &devicePixels)
{
    if (devicePixels == m_shown || devicePixels.isEmpty()) return;
    m_shown = devicePixels;
    applyCaps();
}

void VideoPlayer::applyCaps()
{
    if (!m_capsFilter) return;
    QSize s = m_shown.isEmpty() ? QSize(1920, 1080) : m_shown;
    // Frames come before they are turned upright.
    if (m_rotation == 90 || m_rotation == 270) s.transpose();
    s = s.expandedTo(QSize(64, 64));
    GstCaps *caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "BGRx",
                                        "width", GST_TYPE_INT_RANGE, 1, s.width(),
                                        "height", GST_TYPE_INT_RANGE, 1, s.height(),
                                        "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, nullptr);
    g_object_set(m_capsFilter, "caps", caps, nullptr);
    gst_caps_unref(caps);
}

void VideoPlayer::fail(const QString &reason, bool network)
{
    if (m_state == State::Idle) return;
    const int id = m_fileId;
    const QString name = m_fileName;
    qWarning() << "VideoPlayer:" << reason;
    teardown();
    emit frameChanged();
    emit changed();
    emit failed(id, name, network);
}

void VideoPlayer::teardown()
{
    m_timer.stop();
    if (m_box) m_box->owner = nullptr;
    if (m_pipeline) {
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        gst_object_unref(m_pipeline);
        m_pipeline = nullptr;
        m_capsFilter = nullptr;
    }
    m_box.reset();
    m_source.reset();
    m_state = State::Idle;
    m_fileId = 0;
    m_fileName.clear();
    m_wantPlay = m_rebuffering = m_seeking = false;
    m_nextSeek = -1.0;
    m_positionMs = m_durationMs = 0;
    m_frame = {};
    m_rotation = 0;
    m_mirrored = false;
    m_awake.update(false);
}

void VideoPlayer::tick()
{
    if (!m_pipeline) return;

    // Drained here, not by a GLib main loop: this app runs Qt's (see AudioPlayer).
    GstBus *bus = gst_element_get_bus(m_pipeline);
    QString error;
    bool ended = false, settled = false;
    while (GstMessage *msg = gst_bus_pop(bus)) {
        switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR: {
            GError *e = nullptr;
            gchar *dbg = nullptr;
            gst_message_parse_error(msg, &e, &dbg);
            if (error.isEmpty())
                error = QString::fromUtf8(e ? e->message : "error") + QLatin1String(" | ") + QString::fromUtf8(dbg ? dbg : "");
            if (e) g_error_free(e);
            g_free(dbg);
            break;
        }
        case GST_MESSAGE_ELEMENT: {
            // No decoder for the picture: playbin would go on with the sound alone.
            const GstStructure *st = gst_message_get_structure(msg);
            if (st && gst_structure_has_name(st, "missing-plugin")) {
                const GValue *detail = gst_structure_get_value(st, "detail");
                gchar *text = detail ? gst_value_serialize(detail) : nullptr;
                const QString what = QString::fromUtf8(text ? text : "");
                g_free(text);
                if (what.startsWith(QLatin1String("video/")) || what.startsWith(QLatin1String("image/")))
                    error = QStringLiteral("no decoder for ") + what.section(QLatin1Char(','), 0, 0);
                else
                    qInfo() << "VideoPlayer: plays without" << what.left(80);
            }
            break;
        }
        case GST_MESSAGE_TAG: {
            GstTagList *tags = nullptr;
            gst_message_parse_tag(msg, &tags);
            gchar *o = nullptr;
            if (tags && gst_tag_list_get_string(tags, GST_TAG_IMAGE_ORIENTATION, &o)) {
                const QLatin1String v(o);
                const bool mirrored = v.startsWith(QLatin1String("flip-"));
                const int turn = v.endsWith(QLatin1String("-90")) ? 90
                    : v.endsWith(QLatin1String("-180")) ? 180 : v.endsWith(QLatin1String("-270")) ? 270 : 0;
                if (turn != m_rotation || mirrored != m_mirrored) {
                    m_rotation = turn;
                    m_mirrored = mirrored;
                    applyCaps();
                    emit frameChanged();
                }
                g_free(o);
            }
            if (tags) gst_tag_list_unref(tags);
            break;
        }
        case GST_MESSAGE_EOS: ended = true; break;
        case GST_MESSAGE_ASYNC_DONE: settled = true; break;
        default: break;
        }
        gst_message_unref(msg);
    }
    gst_object_unref(bus);
    if (!error.isEmpty()) {
        fail(error);
        return;
    }

    gint64 ns = 0;
    if (gst_element_query_duration(m_pipeline, GST_FORMAT_TIME, &ns) && ns > 0)
        m_durationMs = ns / GST_MSECOND;

    if (settled) {
        m_seeking = false;
        if (m_state == State::Loading) {
            // The first picture is ready.
            setState(m_wantPlay ? State::Playing : State::Paused);
            applyTarget();
        }
    }
    if (!m_seeking && m_nextSeek >= 0.0 && m_durationMs > 0 && m_state != State::Loading) {
        const double at = std::exchange(m_nextSeek, -1.0);
        seekFraction(at, m_nextSeekFinal);
    }
    if (ended && !m_seeking) {
        m_wantPlay = false;
        m_rebuffering = false;
        m_positionMs = m_durationMs;
        setState(State::Ended);
        applyTarget();
        return;
    }
    if (!m_seeking && m_nextSeek < 0.0 && m_state != State::Ended
        && gst_element_query_position(m_pipeline, GST_FORMAT_TIME, &ns))
        m_positionMs = ns / GST_MSECOND;

    // Out of bytes: stop the clock until there is something to play on with.
    if (!m_rebuffering && m_state == State::Playing && m_source->starvedFor(kStarvedMs)) {
        m_rebuffering = true;
        applyTarget();
    } else if (m_rebuffering && m_source->hasRunway()) {
        m_rebuffering = false;
        applyTarget();
    }
    emit changed();
}
