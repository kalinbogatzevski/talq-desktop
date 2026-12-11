#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVector>
#include <atomic>
#include <functional>
#include <memory>

class QThreadPool;

/**
 * The length and loudness of voice messages and audio files, for their cards in
 * the chat: 64 bars, each 0..1, and the duration.
 *
 * The file is fetched ONCE through the same local copy the player uses (the
 * fetcher MainWindow installs writes it where playback looks for it), decoded
 * with GStreamer on a worker thread, and only the result is kept: in memory and
 * in a tiny file per file id + etag under the app's cache folder (`waveforms/`).
 * clear() forgets all of it; it runs on sign-out and on an account change.
 *
 * What starts it:
 *  - observe(): a card on screen, called from paint. It only QUEUES; the work
 *    starts from the event loop, so painting never opens a file or a socket.
 *    Only files of known size up to kAutoLimit are fetched this way, and a
 *    request whose card has not been painted for a while (scrolled away) leaves
 *    the queue before it is started.
 *  - request(): a play or a seek, the user's own action. A voice message up to
 *    kPlayedLimit is fetched then, whatever its size is said to be.
 * A shape already on disk is read at once. At most kDownloads fetches run at a
 * time and one decode. A fetch or decode that fails is not tried again for
 * that file until clear() (a play may still ask again).
 *
 * Same shape as TalQ for Android's VoiceWaveform (talq.app.files), so the two
 * apps draw the same bars for the same file. GUI thread only, except
 * decodeFile(), which blocks and runs on the worker.
 */
class VoiceWaveform : public QObject
{
    Q_OBJECT
public:
    static constexpr int kBars = 64;
    // Fetched for any card on screen up to this size: a 16 kHz WAV of about a
    // minute and a half; far longer for compressed audio.
    static constexpr qint64 kAutoLimit = 3'000'000;
    // After a play or a seek, a voice message up to this size.
    static constexpr qint64 kPlayedLimit = 30'000'000;
    static constexpr int kDownloads = 2;
    // Requests waiting at most (only cards on screen wait, so this is rarely met).
    static constexpr int kMaxQueued = 24;

    struct Shape {
        qint64 durationMs = 0;
        QVector<float> bars;              // kBars values, 0..1
        bool isValid() const { return bars.size() == kBars; }
    };

    // The attachment as the card knows it.
    struct File {
        int fileId = 0;
        QString etag;
        QString name;
        qint64 size = 0;                  // as the server said; 0 = unknown
    };

    // Brings the file to a local path and calls `done` with it, or with an
    // empty string when it could not (quietly: no error box for a card merely
    // on screen). `maxBytes` caps the download.
    using Fetcher = std::function<void(int fileId, const QString &fileName, qint64 maxBytes,
                                       std::function<void(const QString &localPath)> done)>;

    explicit VoiceWaveform(QObject *parent = nullptr);
    ~VoiceWaveform() override;

    void setFetcher(Fetcher fetcher) { m_fetcher = std::move(fetcher); }

    // Paint-safe: an invalid Shape while it is not known.
    Shape shape(int fileId, const QString &etag) const;
    // Paint-safe: queues only (see the class comment).
    void observe(const File &file);
    // A play or a seek: lifts the automatic size limit for a voice message.
    void request(const File &file, bool voiceMessage);
    // Sign-out / account change: work in flight keeps nothing, the memory and
    // disk caches go.
    void clear();

    // Blocking decode of a local audio file (worker thread). Gives up when
    // `cancel` turns true or after a deadline; an invalid Shape on any failure.
    static Shape decodeFile(const QString &path, const std::shared_ptr<std::atomic_bool> &cancel);
    // Loudness per short window -> the kBars bars, scaled as Android does
    // (log curve against the loudest window, floor 0.08). Empty in, empty out.
    static QVector<float> barsFromPeaks(const QVector<float> &peaks);

signals:
    // A shape became known (the row's height does not change: a repaint is enough).
    void shapeReady(int fileId);

private:
    struct Job {
        File file;
        QString key;
        qint64 limit = 0;
        bool userAsked = false;           // request(): not dropped when off screen
        qint64 seenMs = 0;                // last observe(), on m_clock
    };

    static QString keyFor(int fileId, const QString &etag);
    QString cachePath(const QString &key) const;
    bool readCached(const QString &key, Shape *out) const;
    void writeCached(const QString &key, const Shape &shape) const;
    void enqueue(const File &file, qint64 limit, bool userAsked);
    void schedulePump();
    void pump();
    void startDecode();
    void finish(const QString &key, int fileId, const Shape &shape);

    Fetcher m_fetcher;
    QHash<QString, Shape> m_shapes;
    QSet<QString> m_failed;
    QList<Job> m_queue;                   // waiting for a download turn
    QSet<QString> m_busy;                 // queued, downloading or decoding
    struct Decode { QString key; int fileId = 0; QString path; };
    QList<Decode> m_decodeQueue;
    int m_downloads = 0;
    bool m_decoding = false;
    bool m_pumpScheduled = false;
    int m_generation = 0;
    QElapsedTimer m_clock;
    std::shared_ptr<std::atomic_bool> m_cancel;
    QThreadPool *m_pool = nullptr;        // one thread: one decode at a time
};
