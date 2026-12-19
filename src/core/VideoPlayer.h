#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QObject>
#include <QSize>
#include <QString>
#include <QTimer>

#include <memory>

#include <gst/gst.h>

#include "core/MediaStreamSource.h"
#include "core/PowerStateInhibitor.h"

/**
 * Plays ONE video at a time, streamed from the server (MediaStreamSource), as pictures a
 * widget paints (ui/VideoSurface). The sound goes to the default speaker by itself.
 *
 * GStreamer's playbin, as for voice messages (AudioPlayer), with the decoders the calls
 * already ship. What it cannot play it says through failed(), and the caller downloads the
 * file and opens it in another app instead.
 *
 * While a video plays the screen stays on (PowerStateInhibitor). Main thread only.
 */
class VideoPlayer : public QObject
{
    Q_OBJECT
public:
    enum class State { Idle, Loading, Playing, Paused, Ended };
    Q_ENUM(State)

    explicit VideoPlayer(QObject *parent = nullptr);
    ~VideoPlayer() override;

    // `fileSize` as the message says it (0: not known): only speeds up the start.
    void open(int fileId, const QString &fileName, qint64 fileSize, MediaStreamSource::Fetch fetch);
    void play();
    // Asked before anything plays (a voice message being recorded would have the video in it).
    void setMayPlay(std::function<bool()> may) { m_mayPlay = std::move(may); }
    void pause();
    void togglePause();
    void stop();
    // Jump to a fraction (0..1). `final` false while the bar is being dragged: the nearest
    // key frame, quick, and never two jumps at once. True: the exact place.
    void seekFraction(double fraction, bool final = true);
    void seekBy(qint64 ms);
    void setVolume(double volume);      // 0..1, kept for every later video
    void setMuted(bool muted);
    // The size the picture is shown at, in device pixels: frames are made no larger.
    void setShownSize(const QSize &devicePixels);

    State state() const { return m_state; }
    int fileId() const { return m_fileId; }
    QString fileName() const { return m_fileName; }
    bool isActive() const { return m_state != State::Idle; }
    // Playing as far as the user is concerned (it may be loading in the middle of it).
    bool wantsToPlay() const { return m_wantPlay; }
    bool isLoading() const { return m_state == State::Loading || m_rebuffering; }
    qint64 positionMs() const { return m_positionMs; }
    qint64 durationMs() const { return m_durationMs; }
    double progress() const
    { return m_durationMs > 0 ? qBound(0.0, double(m_positionMs) / double(m_durationMs), 1.0) : 0.0; }
    double bufferedFraction() const { return m_source ? m_source->bufferedFraction() : 0.0; }
    double volume() const { return m_volume; }
    bool isMuted() const { return m_muted; }
    // The current picture, not turned; rotation() degrees clockwise turn it upright (a phone
    // held upright records a lying picture and says so).
    QImage frame() const { return m_frame; }
    int rotation() const { return m_rotation; }
    bool isMirrored() const { return m_mirrored; }

signals:
    void frameChanged();
    void changed();          // state, position, volume
    // `network`: the connection was lost; else this file cannot be played here.
    void failed(int fileId, const QString &fileName, bool network);

private:
    struct FrameBox;

    void build();
    void tick();
    void teardown();
    void fail(const QString &reason, bool network = false);
    void applyTarget();
    void applyCaps();
    bool seekToMs(qint64 ms, bool accurate);
    void setState(State s);
    static void elementSetup(GstElement *, GstElement *element, gpointer caps);
    static void sourceSetup(GstElement *, GstElement *source, gpointer self);
    static GstFlowReturn newSample(GstElement *sink, gpointer box);
    static GstFlowReturn newPreroll(GstElement *sink, gpointer box);

    GstElement *m_pipeline = nullptr;
    GstElement *m_capsFilter = nullptr;        // borrowed from the pipeline
    std::unique_ptr<MediaStreamSource> m_source;
    std::shared_ptr<FrameBox> m_box;
    QTimer m_timer;
    State m_state = State::Idle;
    int m_fileId = 0;
    QString m_fileName;
    std::function<bool()> m_mayPlay;
    bool m_wantPlay = false;
    bool m_rebuffering = false;
    bool m_seeking = false;                    // a jump is on its way
    double m_nextSeek = -1.0;                  // the one asked for meanwhile
    bool m_nextSeekFinal = true;
    qint64 m_positionMs = 0;
    qint64 m_durationMs = 0;
    QImage m_frame;
    int m_rotation = 0;
    bool m_mirrored = false;
    double m_volume = 1.0;
    bool m_muted = false;
    QSize m_shown;
    talq::PowerStateInhibitor m_awake;
};
