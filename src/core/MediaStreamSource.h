#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QMutex>
#include <QObject>
#include <QString>

#include <functional>
#include <memory>

#include <gst/gst.h>

class QNetworkReply;

/**
 * Feeds a GStreamer pipeline from a file on the server, a part at a time, so a video
 * starts before it is downloaded and a jump fetches only what it lands on.
 *
 * The bytes come through `Fetch`, as HTTP Range requests: the app's own network stack (its
 * sign-in, its ways in to the server), never GStreamer's. Few and long ones, each flowing on
 * ahead of the reading point: a Nextcloud takes up to a second or more to begin an answer. The
 * pipeline sees a source element of our own (uri()) it can read at any offset, which is what
 * lets an MP4 whose index sits at the end of the file start at once.
 *
 * Threads: everything public is main thread only, attach() excepted. GStreamer asks for bytes on
 * its streaming thread and waits there until they are here or it is told to stop. Our own element
 * and not appsrc: that one queues, and after a jump the bytes queued for the old place can be
 * taken for those of the new one.
 */
class MediaStreamSource : public QObject
{
    Q_OBJECT
public:
    // A GET of the bytes first..last (inclusive). The caller keeps nothing: the source
    // owns the reply.
    using Fetch = std::function<QNetworkReply *(qint64 first, qint64 last)>;

    explicit MediaStreamSource(Fetch fetch, QObject *parent = nullptr);
    ~MediaStreamSource() override;

    // Fetch the start, and the end beside it when the file's size is known (`sizeHint`; an MP4
    // not made for streaming has its index there). ready() once the server has said how big the
    // file is and that it serves parts; failed() if it does not.
    void start(qint64 sizeHint = -1);
    // What playbin opens; registers the source element behind it on first use.
    static const char *uri();
    // Gives that element this stream (playbin's "source-setup"; ANY thread).
    void attach(GstElement *src);

    struct Shared;     // known to the element only

    qint64 size() const;
    // What the file is by its first bytes, as GStreamer caps; empty when not one of the usual
    // video files. Known from ready() on.
    QByteArray containerCaps() const;
    // The pipeline has been waiting for bytes for at least `ms`.
    bool starvedFor(int ms) const;
    // Enough is here past the reading point to play on (or the file's end is).
    bool hasRunway() const;
    // How far past the reading point the file is here without a gap, 0..1 of the file.
    double bufferedFraction() const;

signals:
    void ready();
    // `network`: the server could not be reached for a while; nothing is wrong with the file.
    void failed(const QString &reason, bool network);

private:
    // One request, filling blocks `next`..`last` in order.
    struct Flight {
        QNetworkReply *reply = nullptr;
        qint64 next = 0;
        qint64 last = 0;
        bool checked = false;   // status and Content-Range seen and good
        bool tail = false;      // the file's end, fetched at the start
    };

    void pump();
    void request(qint64 first, qint64 last, bool tail = false);
    void onData(QNetworkReply *reply);
    void onFinished(QNetworkReply *reply);
    bool checkHeaders(const Flight &f);
    void drop(QNetworkReply *reply);
    void evict();
    void fail(const QString &reason, bool network = false);

    Fetch m_fetch;
    std::shared_ptr<Shared> m_shared;
    QHash<QNetworkReply *, Flight> m_flights;
    int m_tries = 0;            // in a row without a byte...
    QElapsedTimer m_silent;     // ...and since when
    bool m_retrying = false;
    bool m_ready = false;
    bool m_failed = false;
};
