#include "core/AudioPlayer.h"

#include <QDebug>
#include <QFileInfo>
#include <QSettings>
#include <QUrl>

namespace {
// 100 ms is the coarsest tick where a progress bar still reads as moving
// rather than stepping. It also bounds how stale the bus is, since errors and
// end-of-stream are drained here rather than from a GLib main loop.
constexpr int kTickMs = 100;

// The shared settings store (the theme and the other app-wide choices live
// there too), so every TalQ install on the PC plays at the same speed.
const char kSpeedKey[] = "voice/speed";

bool isOfferedRate(double rate)
{
    return qFuzzyCompare(rate, 1.0) || qFuzzyCompare(rate, 1.5) || qFuzzyCompare(rate, 2.0);
}
}

AudioPlayer::AudioPlayer(QObject *parent) : QObject(parent)
{
    m_timer.setInterval(kTickMs);
    connect(&m_timer, &QTimer::timeout, this, &AudioPlayer::tick);
    const double stored = QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ"))
                              .value(QLatin1String(kSpeedKey), 1.0).toDouble();
    m_rate = isOfferedRate(stored) ? stored : 1.0;
}

double AudioPlayer::nextRate(double rate)
{
    if (qFuzzyCompare(rate, 1.0)) return 1.5;
    if (qFuzzyCompare(rate, 1.5)) return 2.0;
    return 1.0;
}

void AudioPlayer::setRate(double rate)
{
    if (!isOfferedRate(rate))
        return;
    const bool changedRate = !qFuzzyCompare(rate, m_rate);
    m_rate = rate;
    QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ")).setValue(QLatin1String(kSpeedKey), rate);
    // The clip that is loaded changes speed at once, from where it is. Before
    // its duration is known the start-up seek in tick() applies it.
    if (changedRate && m_pipeline && m_durationMs > 0 && !m_startSeekDue)
        seekToMs(m_positionMs);
    emit changed();
}

bool AudioPlayer::seekToMs(qint64 ms)
{
    if (!m_pipeline)
        return false;
    // ACCURATE rather than KEY_UNIT: an audio file has no key frames worth
    // snapping to, and a speed change must resume where the voice was, not at
    // some earlier sync point.
    const gboolean ok = gst_element_seek(
        m_pipeline, m_rate, GST_FORMAT_TIME,
        GstSeekFlags(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
        GST_SEEK_TYPE_SET, gint64(qMax<qint64>(0, ms)) * GST_MSECOND,
        GST_SEEK_TYPE_NONE, gint64(GST_CLOCK_TIME_NONE));
    if (ok)
        m_positionMs = qMax<qint64>(0, ms);
    return ok;
}

AudioPlayer::~AudioPlayer()
{
    teardown();
}

void AudioPlayer::play(int fileId, const QString &localPath, double startFraction)
{
    // Same clip: this is a resume, not a restart. Clicking a paused bubble
    // must not throw away where the listener had got to.
    if (m_pipeline && fileId == m_fileId && m_path == localPath) {
        if (startFraction >= 0.0)
            seekFraction(startFraction);
        gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
        m_playing = true;
        m_timer.start();
        emit changed();
        return;
    }

    teardown();

    if (!QFileInfo::exists(localPath)) {
        emit failed(fileId, tr("The audio file is no longer on disk."));
        return;
    }

    m_pipeline = gst_element_factory_make("playbin", "talq-audio");
    if (!m_pipeline) {
        // playbin lives in gst-plugins-base; if it is missing the deployment
        // is broken in a way no retry fixes.
        emit failed(fileId, tr("Audio playback is unavailable in this build."));
        return;
    }

    const QByteArray uri = QUrl::fromLocalFile(localPath).toEncoded();
    g_object_set(m_pipeline, "uri", uri.constData(), nullptr);
    // playbin would otherwise open a video window for a file that turns out to
    // carry a video track. This is an audio surface; drop anything else.
    g_object_set(m_pipeline, "video-sink",
                 gst_element_factory_make("fakesink", nullptr), nullptr);
    // At 1.5x and 2x a voice should sound like the same person talking
    // faster, not higher. scaletempo stretches the audio to the playback rate
    // (gst-plugins-good, audiofx). Optional: when it is not deployed the
    // speed still works, with the pitch going up.
    if (GstElement *tempo = gst_element_factory_make("scaletempo", nullptr))
        g_object_set(m_pipeline, "audio-filter", tempo, nullptr);

    m_fileId = fileId;
    m_path = localPath;
    m_positionMs = 0;
    m_durationMs = 0;
    m_pendingStart = startFraction >= 0.0 ? qBound(0.0, startFraction, 1.0) : -1.0;
    // A start point or a speed other than 1x both need a seek, and a seek
    // needs the duration: tick() makes it once that is known.
    m_startSeekDue = m_pendingStart >= 0.0 || !qFuzzyCompare(m_rate, 1.0);

    if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING)
        == GST_STATE_CHANGE_FAILURE) {
        teardown();
        emit failed(fileId, tr("Could not play this audio file."));
        return;
    }

    m_playing = true;
    m_timer.start();
    emit changed();
}

void AudioPlayer::togglePause()
{
    if (!m_pipeline)
        return;
    m_playing = !m_playing;
    gst_element_set_state(m_pipeline, m_playing ? GST_STATE_PLAYING : GST_STATE_PAUSED);
    if (m_playing) m_timer.start();
    else           m_timer.stop();
    emit changed();
}

void AudioPlayer::stop()
{
    if (!m_pipeline)
        return;
    teardown();
    emit changed();
}

void AudioPlayer::seekFraction(double fraction)
{
    if (!m_pipeline)
        return;
    fraction = qBound(0.0, fraction, 1.0);
    if (m_durationMs <= 0 || m_startSeekDue) {
        // Not seekable yet: made by tick() as soon as the duration is known.
        m_pendingStart = fraction;
        m_startSeekDue = true;
        return;
    }
    seekToMs(qint64(fraction * double(m_durationMs)));
    emit changed();
}

void AudioPlayer::teardown()
{
    m_timer.stop();
    if (m_pipeline) {
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        gst_object_unref(m_pipeline);
        m_pipeline = nullptr;
    }
    m_playing = false;
    m_fileId = 0;
    m_path.clear();
    m_positionMs = 0;
    m_durationMs = 0;
    m_pendingStart = -1.0;
    m_startSeekDue = false;
}

void AudioPlayer::tick()
{
    if (!m_pipeline)
        return;

    // Drain the bus here rather than from a GLib main loop: this app runs a Qt
    // event loop, so gst_bus_add_watch's GSource would never be dispatched.
    // MediaDeviceManager notes the same constraint for its device monitor.
    if (GstBus *bus = gst_element_get_bus(m_pipeline)) {
        while (GstMessage *msg = gst_bus_pop_filtered(
                   bus, GstMessageType(GST_MESSAGE_ERROR | GST_MESSAGE_EOS))) {
            const bool isErr = GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR;
            QString reason;
            if (isErr) {
                GError *err = nullptr;
                gchar *dbg = nullptr;
                gst_message_parse_error(msg, &err, &dbg);
                reason = err ? QString::fromUtf8(err->message) : tr("Playback error");
                qWarning() << "AudioPlayer error:" << reason << (dbg ? dbg : "");
                if (err) g_error_free(err);
                g_free(dbg);
            }
            gst_message_unref(msg);
            const int id = m_fileId;
            teardown();
            gst_object_unref(bus);
            if (isErr)
                emit failed(id, reason);
            emit changed();
            return;
        }
        gst_object_unref(bus);
    }

    gint64 pos = 0, dur = 0;
    if (gst_element_query_position(m_pipeline, GST_FORMAT_TIME, &pos))
        m_positionMs = pos / GST_MSECOND;
    if (gst_element_query_duration(m_pipeline, GST_FORMAT_TIME, &dur))
        m_durationMs = dur / GST_MSECOND;

    // The start-up seek: the point a waveform click asked for and/or the
    // chosen speed. A seek refused while the pipeline is still settling is
    // simply tried again on the next tick.
    if (m_startSeekDue && m_durationMs > 0) {
        const qint64 at = m_pendingStart >= 0.0
            ? qint64(m_pendingStart * double(m_durationMs)) : m_positionMs;
        if (seekToMs(at)) {
            m_startSeekDue = false;
            m_pendingStart = -1.0;
        }
    }

    emit changed();
}
