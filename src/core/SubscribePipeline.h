#pragma once

#include <QObject>
#include <memory>
#include <mutex>
#include <gst/gst.h>
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>
#include "SignalingClient.h"
#include "VideoFrameProvider.h"
#include "FrameHandoff.h"

/**
 * Receive-only GStreamer webrtcbin pipeline for MCU subscription.
 * Receives audio from the MCU for one remote participant.
 * MCU sends an offer; we create an answer.
 *
 * Thread safety: all GStreamer callbacks marshal to Qt main thread.
 */
class SubscribePipeline : public QObject
{
    Q_OBJECT

public:
    explicit SubscribePipeline(const QString &remoteSessionId, QObject *parent = nullptr);
    ~SubscribePipeline() override;

    bool start(const QString &stunServer, const QList<TurnServer> &turnServers = {},
               const QString &audioOutputDeviceId = {});
    void stop();

    // Move this peer's audio playback to another output endpoint without tearing the subscription down.
    // Empty = the system default. Returns false when no audio sink is live yet (the next audio pad then opens deviceId).
    // Also false when the live sink cannot switch in place (not a wasapi2sink): it plays on where it is.
    bool setAudioOutputDevice(const QString &deviceId);

    // Where this peer's audio should play, shared with the GStreamer pool-thread task that
    // moves a live sink (it holds its own shared_ptr, never `this`). Same as
    // SubscribeWebrtcSrc::AudioOutputCell. Public only so the .cpp's helper can name it.
    struct AudioOutputCell {
        std::mutex wantedMx;   // guards `wanted`; never held while calling into a sink
        QByteArray wanted;     // WASAPI endpoint id; empty = the system default
        std::mutex applyMx;    // one device set at a time
    };

    void setRemoteOffer(const QString &sdp);
    void addIceCandidate(const QString &candidate, int sdpMLineIndex, const QString &sdpMid);
    QString remoteSessionId() const { return m_remoteSessionId; }
    bool isRunning() const { return m_running; }
    VideoFrameProvider *videoProvider() const { return m_videoProvider; }
    QString videoCodec() const { return m_videoCodec; }
    QString videoDecoder() const { return m_videoDecoder; }
    void requestKeyframe();   // 0.52.15 — on-demand RTCP PLI (screen-sub startup-grace re-PLI)

signals:
    void localAnswerReady(const QString &sdp);
    void iceCandidateReady(const QString &candidate, int sdpMLineIndex, const QString &sdpMid);
    void iceStateChanged(const QString &state);
    void iceGatheringComplete();           // ICE gathering done → endOfCandidates
    void error(const QString &message);
    void mediaStateReceived(const QString &type);
    // Emitted when peer sends a `{"type":"talq.client",...}` data channel
    // message. Used to display "TalQ/X.Y.Z" in the call UI.
    void peerClientInfo(const QString &client, const QString &version);

private:
    void cleanup();

    GstElement *m_pipeline = nullptr;
    GstElement *m_webrtcbin = nullptr;
    QString m_remoteSessionId;
    std::shared_ptr<AudioOutputCell> m_audioOutput{std::make_shared<AudioOutputCell>()};
    // The audio playback sink createAudioChain built, with OUR ref. createAudioChain runs
    // on a streaming thread and setAudioOutputDevice on the Qt thread, hence the mutex.
    GstElement *m_audioSink = nullptr;
    std::mutex  m_audioSinkMutex;
    bool m_running = false;
    bool m_remoteDescSet = false;
    QList<QPair<int, QString>> m_pendingCandidates;
    guint m_busWatchId = 0;

    VideoFrameProvider *m_videoProvider = nullptr;
    // 0.62.4 — bounded hand-off for the INCOMING SCREEN SHARE. 0.62.1 gated the
    // camera paths but missed this one, which is the heaviest producer of all:
    // a 1080p share software-decoded on a weak box. See FrameHandoff.h.
    talq::FrameHandoffGate m_videoHandoff;
    GstElement *m_videoAppsink = nullptr;
    GstElement *m_videoConvert = nullptr;  // decodebin pad-added links here
    GstElement *m_videoDecode = nullptr;   // decodebin; PLI on its sink pad
    QTimer *m_pliTimer = nullptr;
    // 1.2.2 -- receive totals of the screen stream, logged every 10 s as [SCREENRX] (logRxStats).
    QTimer *m_rxStatsTimer = nullptr;
    quint64 m_rxPrevPushed = 0, m_rxPrevLost = 0, m_rxPrevRtx = 0, m_rxPrevRtxOk = 0;
    void logRxStats();
    bool m_audioChainCreated = false;
    QString m_videoCodec;    // "VP8", "H264"
    QString m_videoDecoder;  // "NVDEC", "DXVA", "Software"

    void createAudioChain(GstPad *pad);
    void createVideoChain(GstPad *pad, const gchar *encoding);

    static void onIceCandidate(GstElement *webrtc, guint mlineIndex, gchar *candidate, gpointer userData);
    static void onPadAdded(GstElement *webrtc, GstPad *pad, gpointer userData);
    static void onDecodebinPad(GstElement *decodebin, GstPad *pad, gpointer userData);
    static void onAnswerCreated(GstPromise *promise, gpointer userData);
    static void onIceStateChanged(GObject *obj, GParamSpec *pspec, gpointer userData);
    static void onIceGatheringStateChanged(GObject *obj, GParamSpec *pspec, gpointer userData);
    static GstFlowReturn onNewVideoSample(GstAppSink *sink, gpointer userData);
    static void onDataChannel(GstElement *webrtc, GstWebRTCDataChannel *channel, gpointer userData);
    static void onDataChannelMessage(GstWebRTCDataChannel *channel, gchar *str, gpointer userData);
};
