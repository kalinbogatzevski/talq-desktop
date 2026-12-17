#pragma once

#include <QObject>
#include <QTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QVector>
#include <QPair>
#include <QByteArray>
#include <QPointer>
#include <functional>
#include "core/ApiClient.h"
#include "core/SignalingClient.h"
#include "core/PublishPipeline.h"
#include <gst/app/gstappsink.h>   // GstAppSink (for the #13 preview new-sample callback)
#include "core/SubscribePipeline.h"
#include "core/SubscribeWebrtcSrc.h"
#include "core/MediaDeviceManager.h"
#include "core/VideoFrameProvider.h"
#include "core/ScreenSharePipeline.h"
#include "core/ShareStartPolicy.h"
#include "core/EncodeTier.h"
#include "core/SubscriberStallPolicy.h"
#include "core/PublisherStallPolicy.h"
#include "core/SignalQualityPolicy.h"
#include "core/CallParticipant.h"
#include "core/MediaLoadController.h"   // 0.51.x dynamic encode/decode load controller
#include "core/FpsRampPolicy.h"         // 0.61.0 weak-tier solo slow-start fps ramp
#include "core/FrameHandoff.h"          // bounded frame hand-off to the Qt main thread
#include "core/PowerStateInhibitor.h"   // keep the machine awake during a call
#include "core/MemShedPolicy.h"         // host-protection memory-shed decision (onLoadTick)
#include "core/ShareCapPolicy.h"        // screen-share quality level -> encode cap
#include "core/SubscribeOfferPolicy.h"  // parked offers, per-sid candidate routing, requestoffer gate
#include "core/CallJoinPolicy.h"        // STUN/TURN cache, media-start barrier, join-failure decisions
#include "core/EarlyOfferPolicy.h"      // #130: an answered call offers its media while the join is on its way
#include "core/RingPrebuildPolicy.h"    // #130 part 2: the microphone-only publisher built while a call rings
#include "core/CallRecoveryPolicy.h"    // publisher rebuild deadline/gates, subscriber recovery by phase
#include "core/SubscriberRxStallPolicy.h" // inbound packets-received stall (audio-only peers)
#include "core/SubscriberIceStallPolicy.h" // ICE "new" with zero remote candidates (any peer, video or not)
#include "core/SilentPeerReaskPolicy.h"   // connected, microphone on, no sound: ask again with growing gaps
#include "core/PublisherSidPolicy.h"      // stale answers/candidates for a replaced camera sid
#include "core/SecondDeviceRingPolicy.h"  // no ring / no status revert for a call we're in elsewhere

class BackgroundEngine;   // #20 — owned by CallManager; lives across calls.
class ConversationListModel;
class ShareOverlay;       // #72 — coloured monitor border while screen-sharing.

class CallManager : public QObject
{
    Q_OBJECT
    Q_PROPERTY(CallState state READ state NOTIFY stateChanged)
    Q_PROPERTY(bool isMuted READ isMuted NOTIFY muteChanged)
    Q_PROPERTY(bool isCameraOn READ isCameraOn NOTIFY cameraChanged)
    Q_PROPERTY(bool isCameraUnavailable READ isCameraUnavailable NOTIFY cameraChanged)
    Q_PROPERTY(int callDuration READ callDuration NOTIFY durationChanged)
    Q_PROPERTY(QString remotePeerName READ remotePeerName NOTIFY callInfoChanged)
    Q_PROPERTY(QString remotePeerId READ remotePeerId NOTIFY callInfoChanged)
    Q_PROPERTY(double audioLevel READ audioLevel NOTIFY audioLevelChanged)
    Q_PROPERTY(QString callStats READ callStats NOTIFY callStatsChanged)
    Q_PROPERTY(VideoFrameProvider* remoteVideoProvider READ remoteVideoProvider NOTIFY remoteVideoProviderChanged)
    Q_PROPERTY(VideoFrameProvider* localVideoProvider READ localVideoProvider NOTIFY localVideoProviderChanged)
    Q_PROPERTY(QString statusDetail READ statusDetail NOTIFY statusDetailChanged)
    Q_PROPERTY(bool callsAvailable READ callsAvailable CONSTANT)
    Q_PROPERTY(QString callsUnavailableReason READ callsUnavailableReason CONSTANT)
    Q_PROPERTY(bool remoteVideoMuted READ remoteVideoMuted NOTIFY remoteMediaChanged)
    Q_PROPERTY(bool remoteAudioMuted READ remoteAudioMuted NOTIFY remoteMediaChanged)
    Q_PROPERTY(QString remotePeerClient READ remotePeerClient NOTIFY callInfoChanged)

public:
    // Reconnecting sits between Active and Ending: the call is logically
    // still up but the publisher media path is being actively rebuilt after
    // an ICE failure (never-drop reconnect — we never auto-drop). Appended before
    // Ending so Idle..Active keep their existing int values; consumers
    // compare by enum name, not literal.
    enum CallState { Idle, Outgoing, Incoming, Connecting, Active, Reconnecting, Ending };
    Q_ENUM(CallState)

    // True only once a call has fully torn down (Idle) or is tearing down
    // (Ending). Used to reject signaling — subscriber/screen OFFERS and ICE
    // CANDIDATES — that the MCU emits a beat after we hang up: without this an
    // in-flight offer rebuilds a pipeline post-teardown and plays the peer's
    // audio with no call screen (orphan-audio-after-hangup, seen in the
    // dual-call/glare case). It deliberately does NOT cover Outgoing/Incoming:
    // during an outgoing MCU ring the publisher legitimately exchanges trickle
    // ICE with Janus (remote candidates arrive from our OWN session and it needs
    // them to connect), and a peer already in an open room can offer before we
    // reach Connecting. Mirrors the established m_state!=Idle&&!=Ending guard.
    bool callTornDown() const {
        return m_state == Idle || m_state == Ending;
    }

    explicit CallManager(ApiClient *api, SignalingClient *signaling, MediaDeviceManager *deviceMgr, QObject *parent = nullptr);

    CallState state() const { return m_state; }
    // The conversation token of the current (or last) call. Valid whenever
    // state() != Idle; used by MainWindow to keep the signaling session
    // pinned to the call's room while a call is in progress.
    QString callToken() const { return m_callToken; }

    // --- call recording (`recording-v1`) --------------------------------
    // Talk's state for the room we are in: 0 none, 1 video, 2 audio,
    // 3/4 starting, 5 failed. Non-zero means a recording is running or about
    // to be, and EVERY participant must be shown that -- being recorded
    // without knowing is the one thing this feature must never allow.
    int recordingState() const;
    bool isRecording() const { return recordingState() != 0; }
    // Whether the server offers recording at all (config.call.recording).
    void setRecordingAvailable(bool v) { m_recordingAvailable = v; }
    // The server advertises `raise-hand`.
    void setRaiseHandAvailable(bool v) { m_raiseHandAvailable = v; }
    // Not in a call of two: there is nobody to wait for a turn behind.
    bool canRaiseHand() const { return m_raiseHandAvailable && !isOneToOneCall(); }
    bool isHandRaised() const { return m_handRaised; }
    bool recordingAvailable() const { return m_recordingAvailable; }
    // Whether THIS user may start/stop it. Both routes are
    // #[RequireLoggedInModeratorParticipant], so a non-moderator must not be
    // offered the control rather than be handed a 403.
    void setCanControlRecording(bool v) { m_canControlRecording = v; }
    bool canControlRecording() const { return m_canControlRecording && m_recordingAvailable; }
    // `video` false records audio only (Room::RECORDING_AUDIO).
    void startRecording(bool video);
    void stopRecording();
    bool isMuted() const { return m_muted; }
    // What the LOCAL surface (mic button, PiP chip, self tile) shows for the
    // mic: live only when the user has not muted AND the mic actually opened --
    // the same rule as what the peers are told (sendingAudio()). isMuted() stays
    // the user's own mute intent; a dead mic must not read as "mic on".
    bool isMicLive() const { return sendingAudio(); }
    bool isCameraOn() const { return m_cameraOn; }
    // True when the camera device failed to open during this call (missing,
    // in use by another app, or blocked by OS privacy). Distinct from
    // "camera off" (a deliberate user toggle): the call surface uses this to
    // show a "Camera unavailable" notice instead of a silent black tile.
    bool isCameraUnavailable() const { return m_cameraUnavailable; }
    // 0.52.12 — the call UI calls this when a real self-camera frame arrives, so a
    // stale "camera unavailable" notice clears the moment the device recovers
    // (it was otherwise only cleared on a fresh call or a manual re-toggle).
    void cameraFrameConfirmed();
    // True when the microphone could not be opened during this call (missing,
    // in use by another app, OS-blocked, or a device id wasapi2 couldn't
    // resolve) and the publisher fell back to a SILENT source. The call still
    // runs (video + receive intact); the surface shows a "microphone
    // unavailable" banner instead of pretending the mic is live.
    bool isMicUnavailable() const { return m_micUnavailable; }
    // The device lists and the current pick, for the call window's device
    // menus. A pick goes through MediaDeviceManager (pick*() from the call
    // window, setSelected*() from Settings); CallManager applies it to a live
    // call itself (see applyDeviceSelection), so both places switch devices
    // the same way.
    MediaDeviceManager *deviceManager() const { return m_deviceManager; }
    // #155 -- true while a mic or camera pick rebuilds the publisher: set when
    // applyDeviceSelection() enters Reconnecting for it, cleared when the call
    // is Active again or ends. It only flips together with a state change, so
    // stateChanged() is its change signal.
    bool isSwitchingDevice() const { return m_switchingDevice; }
    // The output endpoint the call's pipelines play on now (empty = system
    // default). After a failed switch that is the default, while the saved
    // pick still names the endpoint that failed.
    QString liveOutputId() const;
    // An endpoint that failed to open after a switch in this call (empty =
    // none). applyDeviceSelection() does not try it again on its own.
    QString failedOutputId() const { return m_failedOutputId; }
    // Forget failedOutputId(), so the next pick of that endpoint is tried again.
    void retryFailedOutput();
    // 0.52.5 — non-empty while our OWN camera SEND quality is degraded for a
    // reason the user should see (software encoding, or shed to the 480p floor
    // under load). Drives a persistent amber chip on the call surface. A Capable
    // box with a working HW encoder stays empty (it sends full quality). Cleared
    // when full quality resumes / on teardown.
    QString videoQualityNotice() const { return m_videoQualityNotice; }
    // 0.52.10 — derive duration from an elapsed timer started once on the first
    // Active, NOT from a counter that the reconnect/re-Active path zeroes (which
    // showed 00:00 mid-call after a "waiting for others" resync).
    int callDuration() const { return m_callElapsed.isValid()
                                      ? int(m_callElapsed.elapsed() / 1000) : 0; }
    QString remotePeerName() const { return m_remotePeerName; }
    QString remotePeerId() const { return m_remotePeerId; }
    double audioLevel() const { return m_audioLevel; }
    QString callStats() const { return m_callStats; }
    VideoFrameProvider *remoteVideoProvider() const { return m_remoteVideoProvider; }
    VideoFrameProvider *localVideoProvider() const { return m_localVideoProvider; }
    // 0.41.1-beta — local self-preview of the screen being shared.
    // Returns nullptr unless a screen-share pipeline exists and the
    // BGRx appsink tee is wired (which depends on gst-plugins-base).
    VideoFrameProvider *localScreenPreviewProvider() const;
    QString statusDetail() const { return m_statusDetail; }
    bool callsAvailable() const { return m_callsAvailable; }
    QString callsUnavailableReason() const { return m_callsUnavailableReason; }
    bool remoteVideoMuted() const { return m_remoteVideoMuted; }
    bool remoteAudioMuted() const { return m_remoteAudioMuted; }
    QString remotePeerClient() const { return m_remotePeerClient; }
    QString gpuAccelStatus() const { return m_gpuAccelStatus; }
    talq::GpuClass gpuClass() const { return m_gpuClass; }
    QString activeVideoCodec() const;
    QString activeVideoDecoder() const;
    // Publish (or screen-share) encoder, e.g. "H264 · nvh264enc · hw".
    QString activeVideoEncoder() const;
    // Whether the active video encoder is hardware-accelerated (pill tint).
    bool activeVideoEncoderIsHw() const;
    // Decoded resolution of the incoming stream (active simulcast layer),
    // e.g. "1280×720"; empty until the first frame decodes.
    QString activeRxResolution() const;
    // #76 -- a remote peer is sharing their screen TO us; remoteScreenResolutionLabel()
    // returns the EXACT received share resolution ("W×H") so the stage can show the
    // SHARE size during a share instead of the sharer's camera substream (pinned to
    // LOW while they share). Exact size, not a bucketed tier: a shared window / 16:10
    // display height doesn't map to a display standard.
    bool hasRemoteScreen() const;
    QString remoteScreenResolutionLabel() const;
    // Peak decoded height observed from the remote this call (across substream
    // switches) — the honest basis for the receive-quality dropdown's HIGH
    // label, instead of guessing from our OWN send setting. 0 until a frame
    // decodes. Reset on call teardown.
    int peerPeakRxHeight() const { return m_peerPeakRxHeight; }
    // Send resolution + live bitrate, e.g. "1280×720 · 2.5 Mbps".
    QString videoTxLabel() const;
    // Current outbound stream bandwidth (GCC-applied video + Opus audio),
    // e.g. "↑ 2.45 Mbps". Empty when nothing is being sent.
    QString streamBandwidthLabel() const;
    // Numeric outbound bitrate (Mbps) for the telemetry bandwidth gauge.
    double txBitrateMbps() const;
    // Measured (not commanded) send fps for the self-tile badge — cached ONCE
    // per ~2s stats tick in updateCallStats(); NEVER call the mutating
    // PublishPipeline::sendFps() drain from paint code (repaints at ~30 fps
    // would corrupt the measurement).
    int sendFps() const { return m_sendFps; }
    // Telemetry: the routing this call actually selected — the TURN hosts a new
    // pipeline would be built with, in relay-plan order (probe RTT first), and
    // the signaling/HPB server host.
    QString selectedTurnLabel() const;
    QString selectedSignalingLabel() const;
    // Measured RTT (ms) to the selected TURN relay / HPB from the nearest-server
    // probes, or -1 if unknown. For the telemetry ROUTING readout.
    int selectedTurnRttMs() const;

    // Telemetry: how this call's outbound media is actually travelling --
    // relayed through a TURN server or straight out -- and whether a proxy is
    // carrying it. Empty until ICE settles. Local display only; TalQ reports
    // nothing anywhere (see PRIVACY.md).
    QString selectedMediaPathLabel() const;
    int selectedSignalingRttMs() const;

    // startMuted: join with the mic muted (only "add to call" moving a muted user
    // from a 1:1 call into the new group call passes true).
    Q_INVOKABLE void startCall(const QString &token, bool withVideo, bool startMuted = false);
    // #78 (add-to-call) -- pull the peer who is calling us (from their 1:1
    // conversation callerToken) into our ACTIVE call. Group active call: add
    // them + ring them in. 1:1 active call: promote to a new group with self +
    // current peer + caller (NC won't add a 3rd to a one-to-one room), then
    // leave the 1:1 call and start that group call, which rings both (#183).
    // Async; reports via addToCallResult.
    Q_INVOKABLE void addPeerToActiveCall(const QString &callerToken, const QString &callerName);
    Q_INVOKABLE void setRemotePeerInfo(const QString &name, const QString &peerId);
    Q_INVOKABLE void acceptCall(bool withVideo);
    // Inject the conversation list so call logic can read the room type
    // (1 = one-to-one) via isOneToOneCall().
    void setConversations(ConversationListModel *c) { m_conversations = c; }
    Q_INVOKABLE void declineCall();
    // True when the current incoming/active call was offered with video, so
    // the incoming UI can offer an "answer with video" choice.
    bool callHasVideo() const { return m_withVideo; }
    Q_INVOKABLE void setUserActionReady();
    Q_INVOKABLE void hangUp();
    // #80 -- the peer we're ringing auto-replied "busy" (they're on another
    // call). Called by the app layer when a chat message with the busy marker
    // arrives in the conversation we're placing a call to. Plays the busy tone
    // + surfaces peerBusy() for a popup. No-op unless we're still ringing out.
    void onPeerBusy(const QString &peerName);
    // Best-effort: free the server-side call participant on a clean exit
    // (window close / quit / logout) WITHOUT tearing pipelines, then
    // briefly flush the DELETE so it lands before the process exits.
    // Idempotent — safe to call when not in a call.
    void leaveCallBeacon();
    Q_INVOKABLE void toggleMute();
    Q_INVOKABLE void toggleHand();
    Q_INVOKABLE void toggleCamera();
    // presentation=true lifts THIS share's cap to the user's stored level (up
    // to 4K) at 30 fps; false clamps it to 1080p at 15 fps. Per-share only — it
    // never rewrites Video/screenShareQuality.
    Q_INVOKABLE void startScreenShare(int monitorIndex = 0, quintptr windowHandle = 0,
                                      bool presentation = false);
    Q_INVOKABLE void stopScreenShare();
    bool isScreenSharing() const { return m_screenSharing; }
    // 0.53.1 — true when the active share is a single WINDOW (not a full monitor).
    // The presenter self-view stage is shown ONLY for window shares: a MONITOR
    // share usually contains the TalQ window, so promoting the live share to the
    // stage makes the capture grab TalQ-showing-the-share → a frozen hall-of-mirrors
    // (and the near-static content stalls the receiver into a rebuild). Window shares
    // capture only that app window, so there's no feedback.
    bool screenShareIsWindow() const { return m_ssWindowHandle != 0; }
    // Index into QApplication::screens() of the monitor being shared (the share
    // picker assigns it from that same list). Only meaningful for a MONITOR
    // share (screenShareIsWindow()==false) — lets the stage tell whether the
    // call window sits on the very monitor we're sharing (hall-of-mirrors) or a
    // different display (safe to show the live self-share).
    int shareMonitorIndex() const { return m_ssMonitorIndex; }
    // Runtime screen-share quality. Levels: 0=720p 1=1080p(default)
    // 2=1440p 3=Native. Changing it while sharing does a quick managed
    // re-share at the new cap, reusing the already-picked target.
    Q_INVOKABLE void setScreenShareQuality(int level);
    int screenShareQuality() const { return m_ssQuality; }

    // #132 simulcast: ask the SFU to forward substream `substream`
    // (0=180p / 1=360p / 2=720p) for our subscription to `sessionId`.
    // Driven by CallStage from the on-screen tile size (stage→2, gallery
    // →1, strip→0). Deduped per peer; re-sent when the subscriber (re)
    // connects. Janus adapts DOWN on its own if the link can't sustain
    // the requested layer, so this is an upper bound, not a guarantee.
    Q_INVOKABLE void requestPeerVideoQuality(const QString &sessionId, int substream, bool manual = false);

    // 0.51.x dynamic load controller — receive actuator. Cap every peer's
    // received substream at `substreamCap` (min with the tile-size want), EXEMPT
    // the focused/largest tile unless `capFocused`. Re-sends selectStream only
    // where the effective substream changed. Idempotent. See MediaLoadController.h.
    void applyReceiveLoadCaps(int substreamCap, bool capFocused);

    // Incoming-call ringtone roster (id, label) for the Settings dropdown
    // + persistence under Calls/incomingRingtone. "default" = synthesized
    // TalQ ring; classic/bright/soft = bundled CC0 rings; "none" = silent.
    static QVector<QPair<QString, QString>> ringtones();
    // Play a ringtone once (no loop) for the Settings preview. Static so the
    // Settings dialog can audition without a live CallManager instance.
    static void auditionRingtone(const QString &id);
    // Own status is Do Not Disturb: an incoming call is ignored entirely -- no
    // ring, no call window (ringIncomingCall). Switching DND on WHILE a call is
    // ringing also stops that ring. Calls the user places or is already in are
    // untouched.
    void setDoNotDisturb(bool on);
    // `hook(proceed)` reads the user's status now and must call `proceed` exactly
    // once, soon - after the answer is applied, or at once if it was read moments
    // ago, or after a short cap if the read is slow or fails. Used before a call
    // is DROPPED because Do Not Disturb is believed on: that belief can be stale
    // (DND switched off on another device, or remembered from the last run), and
    // losing a real call to it is the worse mistake. It is deliberately NOT used
    // before a call rings: waiting there hides a pending call from the ring state
    // machine (see detectIncomingCall). Unset = no re-read.
    using FreshStatusHook = std::function<void(std::function<void()> proceed)>;
    void setFreshStatusHook(FreshStatusHook hook) { m_freshStatusHook = std::move(hook); }
    VideoFrameProvider *remoteScreenProvider() const { return m_remoteScreenProvider; }
    void onIncomingCallDetected(const QString &callerName, const QString &token, int callFlag);
    // #77 -- called from onIncomingCallDetected when a second call arrives while
    // we're already in a call: notify us + auto-reply "busy" to the caller
    // (once per call token) instead of silently dropping it.
    void maybeReplyBusy(const QString &callerName, const QString &token);
    void playBusyTone();   // #80 -- one-shot :/sounds/busy_soft.wav
    // #78 add-to-call helpers (async):
    void addAndRingIntoCall(const QString &token, const QString &userId, const QString &name);
    void promoteOneToOneToGroup(const QString &callerUserId, const QString &callerName);
    // #183: the group conversation made for a call that does not start is KEPT on every
    // failure path (promoteOneToOneToGroup logs why); a failed add may still have added the
    // person, and deleting a room someone opened is worse than a stray empty conversation.

    // Multi-party model. Stable order: self first, then join order. The
    // legacy 1:1 getters above keep working (P2P = self + one remote).
    QList<CallParticipant*> participants() const { return m_participantOrder; }
    CallParticipant *selfParticipant() const { return m_selfParticipant; }

    // #20 — long-lived BackgroundEngine. Owned here so it persists across
    // calls (saves the GL context creation cost on every call). The
    // current PublishPipeline reads it at construction. Public for the
    // PublishPipeline wire-up + the Settings live-apply path.
    BackgroundEngine *backgroundEngine() const { return m_backgroundEngine; }

    // Published by CallStage on every relayout: the peers rendered on the STAGE (the
    // big tile(s)). The receive-load cap exempts exactly these and nothing else.
    void setStagePeers(const QSet<QString> &peers);

public slots:
    // #20 — re-read Talk/Backgrounds/* from QSettings and push to the
    // BackgroundEngine. Hooked to SettingsDialog::backgroundSettingsChanged
    // so changes apply live without rebuilding the publisher pipeline.
    void applyBackgroundSettings();

signals:
    void stateChanged();
    void muteChanged();
    void handChanged();
    void cameraChanged();
    void durationChanged();
    void callInfoChanged();
    void incomingCall(const QString &callerName, const QString &token, bool withVideo);
    // #77 -- a second call arrived while we're already in a call. busyIncomingCall
    // drives a "called while you were busy" desktop notification for us;
    // busyAutoReply asks the app layer to post a one-line "on another call" chat
    // reply to the caller (their busy signal — Talk has no native one).
    void busyIncomingCall(const QString &callerName, const QString &token);
    void busyAutoReply(const QString &token, const QString &text);
    // #80 -- the peer we were ringing is on another call (their TalQ told us via
    // the busy marker). App layer shows a "<peer> is on another call" popup.
    void peerBusy(const QString &peerName);
    // #78 -- add-to-call outcome for the UI (ok + a human-readable message).
    void addToCallResult(bool ok, const QString &message);
    void callEnded(const QString &reason);
    // A call we tried to place was rejected by the SERVER (e.g. HTTP 5xx on
    // POST call/{token}) and could not be established. Distinct from callEnded
    // (a normal terminal teardown): this carries a plain-language title +
    // message the UI shows as a prominent, must-dismiss dialog, so a server
    // outage never looks like a silent, unexplained call drop.
    void callFailed(const QString &title, const QString &message);
    // Fires when the leaveCall DELETE actually returns from the server.
    // Distinct from callEnded (which fires synchronously in teardown so
    // the UI never blocks on the network). Consumers that need server-
    // side state to be settled — currently the UserStatus call-status
    // revert, which would 404 if it ran before the server processed the
    // leave — should listen here. If the network is dead, this signal
    // never fires; the server's own session timeout handles cleanup.
    // Emitted only for a call THIS device sent a join POST for: a ring that
    // timed out, was declined or was answered on another device never set the
    // "In a call" status, so there is nothing of ours to revert (2026-09-16 D12).
    // revertStatus: revert the status now. False while a newer call of ours is
    // running; that revert is then owed, and comes with the end of the newer call
    // even if it never joined (talq::planStatusRevertAtLeaveAck).
    void callServerLeaveAcked(bool revertStatus);
    void audioLevelChanged();
    void callStatsChanged();
    void remoteVideoProviderChanged();
    void localVideoProviderChanged();
    void statusDetailChanged();
    void remoteMediaChanged();
    void screenShareChanged();
    void screenShareRetrying();            // share didn't confirm; auto-retrying
    void screenShareFailed(const QString &reason);  // gave up after retries
    void softwareVideoEncoderNotice();     // camera fell back to software (x264); notify once/call
    void videoQualityNoticeChanged();      // 0.52.5 — persistent degraded-send chip text changed
    void screenShareQualityChanged();
    void remoteScreenProviderChanged();
    void participantAdded(CallParticipant *p);
    void participantRemoved(const QString &sessionId);
    void participantsChanged();

private slots:
    void onParticipantJoinedCall(const QString &sessionId, int flags, const QString &displayName);
    void onParticipantLeftCall(const QString &sessionId);
    void onPeerHungUp(const QString &sessionId);
    void onOfferReceived(const QString &fromSessionId, const QString &sdp, const QString &sid);
    void onAnswerReceived(const QString &fromSessionId, const QString &sdp);
    void onAudioLevelUpdated(double level);
    // #155 -- MediaDeviceManager::selectedChanged. Only arms m_deviceSwitchTimer.
    void onDeviceSelectionChanged();

private:
    // Set from PublishPipeline::mediaPathResolved once ICE settles, and RESET
    // per call -- a stale value would report the previous call's route for the
    // opening seconds of the next one. All three are plain cached values so the
    // telemetry row costs nothing to draw at ~30 fps.
    QString m_mediaPathType;       // "host" / "srflx" / "relay"
    QString m_mediaPathRelayProto; // how the relay reaches TURN: udp / tcp / tls
    bool    m_mediaPathViaProxy = false;

    void setState(CallState newState);

    // 0.51.x load controller internals.
    int     effectiveSubstreamFor(const QString &sessionId, int want) const; // apply recv cap + focus exemption
    // Peers currently ON THE STAGE (the big tile(s)). Published by CallStage on every
    // relayout; the receive-load cap exempts exactly these. Replaces the old single
    // focusedPeer(), which could only ever exempt ONE peer — wrong once the
    // active-speaker layout can put two cameras side by side.
    bool isFocusedPeer(const QString &sessionId) const;
    void    sendDesiredSubstream(const QString &sessionId, int substream);   // dedupe + selectStream
    void    startLoadController();   // arm the ~1 s tick for a live call (kill-switch aware)
    void    stopLoadController();    // disarm + reset caps to full on call end
    void    onLoadTick();            // one controller tick → apply send + receive caps
    void joinCallOnServer(bool withVideo);

    // --- Call-join lifecycle (2026-09-16 RCA D3/D5; decisions in core/CallJoinPolicy.h) ---
    // A POST call/{token} can hang 90 s server-side AFTER the join committed, so
    // its response is no longer the only proof we are in the call, and STUN/TURN
    // no longer wait for it. Media starts once BOTH are true: join confirmed
    // (REST 200, HPB participants update listing our session, or a REST
    // reconcile) and ICE servers usable -- whichever arrives last.
    void resetCallJoinState(bool outgoing);          // fresh call: new generation + clean flags
    void onCallJoinPostResult(int gen, const QString &token, bool withVideo, bool ok, int statusCode);
    // A join POST (or session-reset re-register) answered after its call ended.
    void onLateJoinPostResult(const QString &token, bool ok, int statusCode);
    // status 0 / 5xx: GET call/{token} (no backend notification) before any re-POST.
    // verifyingRejection: a 4xx that followed HPB-only confirmation (review CR-4).
    void reconcileCallJoin(int gen, const QString &token, bool withVideo, int failedStatus,
                           bool verifyingRejection);
    // 404 on the join: the room session did not take (CallJoinPolicy.h
    // isRoomSessionLostStatus). Re-enter the room ONCE -- participants/active plus the
    // WS "room" message under the session Talk will bind the join to -- then re-POST.
    // If the re-join itself fails, or does not finish in time, the join fails with the
    // original status exactly as it did before this existed.
    void rejoinRoomThenRepost(int gen, const QString &token, bool withVideo, int failedStatus);
    void onCallJoinConfirmed(const char *source, bool viaHpb);
    void failCallJoin(int statusCode);               // the old "Couldn't start the call" path
    void maybeStartCallMedia();
    void startCallMedia();                           // publisher + peer discovery (was the join callback body)
    // #130 -- an ANSWERED call builds and offers its publisher while the join POST
    // is still on its way (decision: talq::shouldStartPublisherEarly). Tried when
    // the POST goes out and when STUN/TURN land; the rest of startCallMedia (peer
    // discovery, requests for their streams) still waits for the join.
    void maybeStartPublisherEarly();
    // Stop and forget the camera publisher, signals first: its server-side
    // publisher was refused or is gone (room re-join, session reset).
    void dropPublisher(const char *why);
    // Our camera offer to our own session; also sets m_pubOfferBeforeJoin. The one
    // place an offer of buildAndStartPublisher's leaves, held (ring pre-build) or not.
    void sendPublishOffer(const QString &sdp, const QString &pubSid);
    // #130 part 2 -- while an incoming call rings, build the publisher with the
    // microphone only (decision: talq::decideRingPrebuild); its offer and ICE
    // candidates are held in m_ringPrebuild until Answer. Polled from the ring's
    // start (scheduleRingPrebuild) until it builds or never will.
    bool ringPrebuildEnabled() const;
    void scheduleRingPrebuild(int delayMs);
    void maybeStartRingPrebuild();
    // A ring pre-build's pipeline failed: drop it from the event loop (this can fire
    // inside start() or pollBus()), never end the ring.
    void failRingPrebuild(const char *why);
    // acceptCall: carry the pre-build into the answered call (true) or drop it
    // (talq::keepRingPrebuildAtAnswer); then adoptRingPrebuild applies what the
    // call wants (mute, camera) to it.
    bool judgeRingPrebuildAtAnswer();
    void adoptRingPrebuild();
    // Send what the ring pre-build held, on the early offer's gate
    // (talq::shouldReleaseHeldOffer) or at the latest once the join is confirmed.
    void releaseHeldPublisher(const char *why);
    // The once-per-call "camera on the software encoder" chip and notice.
    void noteSoftwareVideoEncoder();
    void flushDeferredRequestOffers();               // requestoffers held until our join was confirmed
    // Request the stream of every in-call peer that has media but no subscriber.
    // Called by the periodic onLoadTick sweep AND the moment our own join is
    // confirmed, so a peer who was already in the call before we answered/joined is
    // subscribed in parallel with our publisher build instead of after it.
    void reconcilePeerSubscriptions(const char *why);
    // A join POST of an ended call may still commit server-side (Talk writes
    // in_call ~90 s late when its notifier hangs): after the hold, GET
    // call/{token} and leave if our session is listed (talq::planCallEnd).
    void scheduleLateJoinCommitCheck(const QString &token, qint64 delayMs);
    // Does a GET call/{token} row's NEXTCLOUD session id belong to this device?
    // Our room join event mapped it to our HPB sid; `selfSid` is that sid as
    // snapshotted by the caller ("" = the live one).
    bool isOwnNcSession(const QString &ncSessionId, const QString &selfSid = QString()) const;
    // Bumped by resetCallJoinState (startCall/acceptCall) and teardown. Every
    // async join / reconcile / STUN-TURN callback captures it; a mismatch means
    // the call it belonged to is gone (hung up, torn down, replaced).
    int  m_callGen = 0;
    int  m_iceFetchStartGen = -1;   // #130: m_callGen when the STUN/TURN fetch in flight (or last) was started
    bool m_joinIsOutgoing = false;    // startCall (true) vs acceptCall (false)
    talq::JoinPostLedger m_joinPosts; // POST call/{token}s of THIS call: sent / in flight / unresolved
    bool m_callMediaStarted = false;  // startCallMedia() already ran for this call
    // #130 -- this call lost an early publisher (refused, room re-join, session
    // reset, failed build): its next one waits for the join, the old order.
    bool m_earlyOfferBlocked = false;
    // #130 -- our camera offer left before the join was confirmed and has no
    // answer yet: the one a "not allowed to publish" refusal can be about.
    bool m_pubOfferBeforeJoin = false;
    // #130 part 2 -- the publisher built while the call rang, and what it produced
    // before Answer. While `holding`, its offer, ICE candidates and end-of-candidates
    // are kept here instead of sent: nothing is published before the user answers.
    // Reset with the publisher (dropPublisher, stopAllPipelines) and by every build.
    struct RingPrebuild {
        struct HeldCandidate {
            QString candidate;
            int     mline = 0;
            QString mid;
        };
        bool    holding = false;        // the current publisher is a ring pre-build not yet sent
        bool    releaseWanted = false;  // answered before its offer was created: send it when it is
        QString pubSid;
        QString offer;
        QList<HeldCandidate> candidates;
        bool    endOfCandidates = false;
        qint64  builtAtMs = 0;
        bool    softwareEncoderNotice = false;   // said at Answer, not over the ring window
    };
    RingPrebuild m_ringPrebuild;
    int  m_ringSerial = 0;              // bumped per ring: a poll scheduled for an earlier ring is void
    bool m_ringPrebuildBlocked = false; // this ring lost its pre-build (failed, declined, second call)
    // The microphone a ring pre-build would open, looked at off the UI thread when the
    // ring starts (talq::describeCaptureEndpoint). No pre-build unless it is built in,
    // on a jack of this PC, or USB (talq::classifyRingCapture, RingPrebuildPolicy.h).
    void probeRingCaptureEndpoint();
    int  m_ringCaptureSerial = 0;       // the ring the last look answered for (0 = none)
    bool m_ringCaptureAllowed = false;  // what that look found (RingCapture::Allowed)
    talq::OwnJoinGate m_ownJoin;      // our own session confirmed in the call

    // STUN/TURN for pipelines. Fetched per call at join time (in parallel with
    // the join POST), refreshed when older than talq::kIceRefreshAfterMs, retried
    // with backoff on failure. A failed refresh never wipes a working list.
    // refreshIceServers(true, ...) forces a re-fetch -- for a signaling session
    // reset, whose rebuilds should not ride the old credentials.
    void refreshIceServers(bool force, const char *reason);
    bool iceServersUsable() const;
    talq::IceServerCache m_iceCache;
    bool m_iceFetchInFlight = false;
    int  m_iceFetchFailures = 0;
    // Asynchronous: invokes `onDone` (if provided) when the DELETE /call
    // response comes back from the server, or immediately if there's no
    // call to leave. Qt's network reply callback fires unconditionally
    // (success, HTTP error, transport timeout) — no safety timer needed.
    // teardown() uses this to gate callEnded so the UserStatusManager
    // revert hits a server already in the post-call state.
    // token + wasJoined are snapshotted by teardown() before it clears
    // m_callToken / m_joinedCall, so the DELETE /call still fires (and the
    // other party gets the "left call" event). Async; onDone runs on the
    // server ACK (or immediately if there was no joined call).
    void leaveCallOnServer(const QString &token, bool wasJoined,
                           std::function<void()> onDone = {});
    void teardown(const QString &reason);
    void stopAllPipelines();
    void startRingtone();
    void stopRingtone();
    int videoDeviceIndex() const;
    // Turns the camera's auto-exposure priority off when Settings > Camera >
    // "Keep full frame rate in dim light" is on (CameraExposurePriority.h).
    void applyKeepFullFpsInDimLight(const char *why);
    bool preferHd1080() const;
    void broadcastMediaState(const QString &media, bool enabled);
    void updateCallFlags();
    // What we tell peers about our microphone: audio is ON only when the user
    // has not muted AND the mic actually opened. A silent-fallback publisher
    // (m_micUnavailable) must never advertise audio -- every flags/mute
    // broadcast goes through here, not through a bare !m_muted.
    bool sendingAudio() const { return !m_muted && !m_micUnavailable; }

    // Upstream Talk requires the signaling room (session + WS room) to be
    // joined before POST call/{token}, or participant/offer events are
    // missed. Runs `next` once that is guaranteed (immediately if already
    // in the room). Used by both the outgoing and incoming paths so they
    // share one ordering.
    void ensureSignalingRoomJoined(std::function<void()> next);

    // Subscribe to a remote peer's stream. Upstream retries `requestoffer`
    // until the MCU delivers an offer; a single send races MCU readiness
    // and yields a connected call with no audio from that peer.
    void requestPeerStream(const QString &sessionId);
    // #bug3 -- if `sessionId` is the 1:1 peer returning from a grace hold (same
    // NC userId), re-adopt + re-subscribe and cancel grace. Returns true if so.
    bool tryAdoptReturningPeer(const QString &sessionId);
    // #bug4 — 1:1 multi-session peer helpers.
    bool isOneToOneCall() const;                          // room type == 1
    bool sendHand(const QString &sessionId);
    void sendHandToAll();
    bool m_handUnsent = false;      // the socket was down: told once it is back
    bool m_raiseHandAvailable = false;
    bool m_handRaised = false;      // down again with every new call
    qint64 m_handChangedAtMs = 0;   // UTC, sent with it
    bool isPeerUserSession(const QString &sessionId) const;
    QString pickPeerSiblingSid() const;
    // The body of onParticipantJoinedCall. `flagsSynthesized` is true only for the
    // REST poll's replay, whose flags are invented (Talk's call list carries no
    // inCall field) and so must never overwrite what is already known about the
    // peer -- see core/CallPeerFlagsPolicy.h.
    void handleParticipantJoined(const QString &sessionId, int flags, const QString &displayName,
                                 bool flagsSynthesized);
    // A subscriber feed died mid-call (SFU end-session / its webrtcbin ICE
    // went "failed" — both happen on a normal publisher renegotiation).
    // Tear down just that subscriber and re-subscribe; never kill the call.
    // askAfterMs > 0: the new request goes out only that long after the old
    // subscriber was dropped (the no-sound re-ask; see m_offerHoldUntil).
    void recoverSubscriber(const QString &sessionId, const QString &reason, int askAfterMs = 0);
    // Another device of OUR OWN account in this call (same userId, another session: the
    // phone, a second PC) has its playback silenced and its video kept. Its microphone hears
    // our speakers, so playing it out builds a feedback loop. No-op until the peer's userId is
    // known; re-applied every stats tick because that userId can arrive late.
    void applyOwnDeviceAudio(const QString &sessionId);
    // A3a — tear down a peer's subscriber WITHOUT re-requesting (the peer's sid
    // is definitively dead, e.g. room/leave): drop the zombie + purge all its
    // requestoffer bookkeeping so the retry tick stops chasing a dead sid.
    void dropSubscriber(const QString &sessionId);
    // D3 — apply the coalesced camera desired-state (m_cameraOn) to the live
    // pipeline; called by m_cameraApplyTimer after toggle mashing settles.
    void applyCameraState();

    // Publisher (our send leg) reconnect — the "never drop"
    // counterpart to recoverSubscriber. recoverPublisher() enters/keeps the
    // Reconnecting state and arms m_pubRetryTimer with backoff (never tears
    // the call down). rebuildPublisherAndReoffer() runs on the timer: it
    // deleteLater()s the dead publisher and rebuilds via buildAndStartPublisher().
    // buildAndStartPublisher() creates the PublishPipeline, wires its signals,
    // starts it on the CACHED m_stunServer/m_turnServers and re-offers; it is
    // also the first-join path (factored out of joinCallOnServer). Returns
    // false if the pipeline failed to start (caller decides retry vs teardown).
    void recoverPublisher(const QString &reason);
    // A peer's mute state from call flags: only the bits that changed since the
    // flags last applied to the tile (talq::muteFromFlags); a report always ends
    // "video unknown".
    void applyPeerFlags(CallParticipant *p, int flags);
    void rebuildPublisherAndReoffer();
    // ringPrebuild (#130 part 2): built while an incoming call rings -- microphone
    // only, the ring preview keeps the self view, its offer and candidates are held
    // (m_ringPrebuild), and the load controller waits for Answer (adoptRingPrebuild).
    bool buildAndStartPublisher(bool ringPrebuild = false);
    // 2026-09-16 RCA D8 (MT-13) -- a rebuild's end: ICE connected/completed/
    // failed, start() failure, session reset, deadline or teardown.
    void concludePublisherRebuild();

    // 2026-09-16 RCA D12 -- incoming-call detection shared by the conversation
    // poll (onIncomingCallDetected) and the HPB participants path, which also
    // knows the ringing peer's session. Both suppress a ring for a call our own
    // user is already in on another device (core/SecondDeviceRingPolicy.h).
    void detectIncomingCall(const QString &callerName, const QString &token, int callFlag,
                            const QString &peerSessionId);
    void ringIncomingCall(const QString &callerName, const QString &token, int callFlag,
                          const QString &peerSessionId, bool restCheckAtRingStart);
    // #183 -- a call rings in another (group) room while we ring someone who told us
    // they are busy: is that person in that call? Then our ring-out gives way and that
    // call rings (talq::ringDuringRingOutNeedsCheck / talq::ringOutGivesWay).
    // `noticeGiven`: that ring had its busy notice already (a held ring), none again.
    void checkRingFromCallee(const QString &callerName, const QString &token, int callFlag,
                             const QString &peerSessionId, bool noticeGiven = false);
    // ...and when their busy reply was not seen here (another chat open, or the ring read
    // first): read it from the room we ring out in, then the check above
    // (talq::ringDuringRingOutReadsBusyReply). The busy notice waits for that read at most
    // talq::kBusyReplyReadMaxWaitMs, and the ring is held for a reply that comes later.
    void readCalleeBusyReply(const QString &callerName, const QString &token, int callFlag,
                             const QString &peerSessionId);
    QString m_ringOutCheckToken;        // the room whose read or check is in flight (one at a time per room)
    // Which read or check set m_ringOutCheckToken: only that one clears it. A read whose
    // wait was cut short gives the room up early, so its late answer must not clear the
    // token of a check started since.
    int m_ringOutCheckGen = 0;
    // The ring a read left a second call, held for talq::kHeldCalleeRingMs (one at a time;
    // token empty = nothing held). A busy reply that comes later (onPeerBusy, or the read's
    // own late answer) still gets it the check above, once: recheckHeldCalleeRing.
    struct HeldCalleeRing {
        QString callerName;
        QString token;
        QString peerSessionId;
        int callFlag = 0;
        int ringOutGen = -1;      // m_callGen and m_callToken of the ring-out it rang during
        QString ringOutToken;
        QElapsedTimer since;      // when it rang (a re-detection keeps the first time)
        bool notified = false;    // its busy notice went out (the read's answer or the cap)
    };
    HeldCalleeRing m_heldCalleeRing;
    void recheckHeldCalleeRing();
    // The person we ring now told us "busy" in the room we ring out in (talq::calleeToldUsBusy).
    bool calleeSaidBusyNow() const;
    // The last "talq/busy" reply from the person we rang (onPeerBusy, while Outgoing):
    // its room and when it came. Kept across ring-outs, so a redial still counts
    // (talq::calleeToldUsBusy).
    QString       m_calleeBusyToken;
    QElapsedTimer m_calleeBusyAt;
    void seedRingParticipants(const QString &token, const QString &peerSessionId,
                              const QString &callerName);
    void onRingPrecheckResult(int gen, const QString &token, talq::OwnPresence presence,
                              const char *source);
    void stopRingingAnsweredElsewhere(const char *source);
    // One GET call/{token} for the ringing call; stops the ring if our own user
    // is in it on another device.
    void checkRingAnsweredElsewhere(const char *source);
    // Our signaling is in `token`'s room and the join is acked: HPB own-session
    // JOINED edges for that call reach us (talq::planRingEvidence).
    bool signalingCoversCallRoom(const QString &token) const;
    talq::OwnPresence ownPresenceFromSignaling(const QString &token) const;
    // GET call/{token} -> our own user in that call on another session?
    void queryOwnPresenceInCall(const QString &token,
                                std::function<void(talq::OwnPresence)> onResult);

    // --- Participant registry (additive; mirrors signaling/pipeline state) ---
    CallParticipant *ensureParticipant(const QString &sessionId, const QString &name);
    // A "joined the call" report for an in-call session: ensure its tile, write
    // the flags talq::decideRegisteredPeerFlags allows, and record a 1:1 peer
    // session in m_peerInCallSids. Returns the flags the report may subscribe on
    // (talq::subscribablePeerFlags).
    int registerPeerTile(const QString &sessionId, const QString &displayName,
                         int flags, bool flagsSynthesized);
    CallParticipant *ensureSelfParticipant();
    void removeParticipant(const QString &sessionId);
    void syncSelfParticipant();
    void clearParticipants();
    QHash<QString, CallParticipant*> m_participants;   // sessionId -> participant
    QList<CallParticipant*> m_participantOrder;         // self first, then join order
    CallParticipant *m_selfParticipant = nullptr;

    ApiClient *m_api;
    bool m_recordingAvailable = false;
    bool m_canControlRecording = false;
    SignalingClient *m_signaling;
    MediaDeviceManager *m_deviceManager = nullptr;
    // MCU dual pipelines
    PublishPipeline *m_publishPipeline = nullptr;
    // The camera publisher's sid for the CURRENT pipeline (minted in
    // buildAndStartPublisher), the sids this call has since REPLACED, and whether
    // the server has proven it tags messages with our sids. An answer/own-session
    // candidate for a replaced sid is ignored ONLY after that proof, because a
    // stock HPB reuses the old publisher and keeps answering with the original sid
    // (PublisherSidPolicy.h). Reset with the pipelines in stopAllPipelines().
    talq::PublisherSidGuard<QString, QStringList> m_pubSidGuard;
    QString m_lastStalePubSidLogged;   // last stale sid already logged
    void noteStalePublisherMessage(const QString &sid, const char *what);   // log once per stale sid

    // #20 background engine — long-lived, parented to CallManager so it
    // outlives individual calls. Constructed in CallManager's ctor.
    BackgroundEngine *m_backgroundEngine = nullptr;
    QHash<QString, SubscribeWebrtcSrc*> m_subscribePipelines;
    QHash<QString, QString> m_subscriberSids;  // sessionId -> current MCU sid
    QSet<QString> m_audioOnlySubs;             // sessionIds whose current subscription has no video section
    // #132 simulcast: per-peer desired receive substream (0/1/2). Default
    // 2 (highest) so a fresh subscription / 1:1 call gets 720p; CallStage
    // refines it down per tile size. Sent via selectStream on connect +
    // on change.
    QHash<QString, int> m_desiredSubstream;
    // 0.51.x load controller — receive side. m_peerSubstreamWant is the RAW
    // tile-size want per peer (before the load cap), so a load-cap or focus
    // change can be re-applied without the UI re-deciding. m_recvLoadSubstreamCap
    // (2 = no cap) + m_recvLoadCapFocused are set by the controller tick.
    QHash<QString, int> m_peerSubstreamWant;
    // Peers CallStage is currently rendering on the stage (the big tile(s)). The only
    // peers the receive-load cap exempts. Empty in the even gallery — which is correct:
    // no tile is privileged there, so the cap must bite everyone.
    QSet<QString> m_stagePeers;
    // A manual receive-quality pick (UI dropdown) per peer: 0/1/2 = pinned,
    // absent = Auto. A pin bypasses the auto load controller in
    // effectiveSubstreamFor (fixes "selecting quality does nothing").
    QHash<QString, int> m_peerManualSubstreamOverride;
    int  m_recvLoadSubstreamCap = 2;
    bool m_recvLoadCapFocused   = false;
    // Host-protection memory watchdog (onLoadTick): hard-shed every peer to the
    // 180p layer when memory genuinely overloads the host, restore when it
    // eases. Decision + thresholds + the 2026-07-13 false-trip field rationale
    // live in core/MemShedPolicy.h; the side effects (applyReceiveLoadCaps +
    // the quality notice) stay in onLoadTick.
    talq::MemShedPolicy m_memShed;
    // The controller itself (pure logic) + its ~1 s tick. Owned here because
    // load is a property of THIS machine, not of any one peer. The synthetic
    // fields feed it on the dev box (NVENC won't overload) until the encode/
    // decode latency probes land; TALQ_DISABLE_LOAD_CONTROLLER is the kill-switch.
    talq::MediaLoadController m_loadController;
    talq::FpsRampPolicy m_fpsRamp;   // 0.61.0 weak-tier solo slow-start fps ramp
    // Guards the INCOMING-CALL SELF-PREVIEW pipeline (m_previewPipeline), not
    // a screen share — ScreenSharePipeline::m_previewHandoff is that one.
    // Renamed in 0.63.x: the old name m_sharePreviewHandoff read as though the
    // share path was already gated, which is part of how 0.62.1 shipped with
    // both screen paths ungated.
    talq::FrameHandoffGate m_selfPreviewHandoff;
    // Main-thread only (SetThreadExecutionState is thread-scoped).
    talq::PowerStateInhibitor m_powerInhibit;
    QTimer m_loadTimer;
    bool   m_loadControllerEnabled = true;
    // Verbose [MEDIA]/[LEAK] call-diagnostic heartbeats — OFF by default. The
    // talq::leak counters always count (cheap), but the per-second qInfo lines
    // + their forced disk sync only fire when this is on. Resolved per call in
    // startLoadController() from TALQ_MEDIA_DIAG (env override) or the
    // persisted Debug/mediaDiagnostics setting. See LeakStats.h.
    bool   m_mediaDiag = false;
    double m_synthEncodeUsage = 0.0;   // TALQ_TEST_ENCODE_USAGE
    double m_synthDecodeUsage = 0.0;   // TALQ_TEST_DECODE_USAGE
    // 1.0.7 -- two terms are left out of the load controller's sample on a Capable box
    // (onLoadTick): the receive-decode estimate where H.264 decodes in hardware and the camera
    // encodes off that decoder's engine (NVENC, or software x264 where a working hardware encoder
    // exists), and the encode reading where the publisher runs nvh264enc in simulcast, on which it
    // measures how late the encoders' output comes, not how busy they are. m_hwH264Decoder: the
    // hardware H.264 decoder decodebin plugs, read once per publisher build in
    // startLoadController; empty = software or none. The encoder is read per tick from
    // PublishPipeline::videoEncoderFactory. The twin controller is fed the RAW estimate and encode
    // reading anyway, and the first tick where the two decide differently is logged, once per call
    // (m_loadExclusionLogged), naming the term or terms left out.
    QString m_hwH264Decoder;
    talq::MediaLoadController m_loadControllerRaw;
    bool    m_loadExclusionLogged = false;
    // 1.0.7 -- the camera send chain's "falling behind" signal (onLoadTick, from
    // PublishPipeline::encQueueFlow: frames into and out of the leaky enc-queue). It stands in for
    // the encode reading where that is left out (the sample's dropBurst) and is logged by default
    // on every box. m_encQFlowTicks: ticks in a row with camera frames flowing (the first 3 are not
    // judged); m_encQBehindRun / m_encQCleanRun: ticks in a row behind / keeping up (the
    // default-log lines fire at 5); m_encQBurstRun: the behind streak toward a drop burst (2),
    // restarted when one fires. The two latches make those lines once per publisher build
    // (startLoadController, like m_loadExclusionLogged), plus one when it catches up.
    // m_encQBurstHeld: a burst's rungs are held -- until the controller is back at L0 its sample
    // carries the whole reading on the send side, so the rungs come from the SEND ladder (onLoadTick).
    // m_encQBurstLogged / m_encQBurstUnlogged / m_encQBurstTicksSinceLine: the first burst line of a
    // publisher build in full, then the bursts since the last line as a count, at most once a minute.
    int     m_encQFlowTicks = 0;
    int     m_encQBehindRun = 0;
    int     m_encQCleanRun  = 0;
    int     m_encQBurstRun  = 0;
    bool    m_encQBurstHeld = false;
    bool    m_encQBurstLogged = false;
    int     m_encQBurstUnlogged = 0;
    int     m_encQBurstTicksSinceLine = 0;
    bool    m_encQBehindLogged    = false;
    bool    m_encQRecoveredLogged = false;
    QHash<QString, int> m_subscriberRecoveries;  // sessionId -> mid-call re-subscribe count (bounded; reset on connect)
    // #bug2 -- per-peer frame-stall watchdog. updateCallStats() ticks each
    // subscriber's SubscriberStallPolicy every 2 s; a feed that delivered frames
    // then froze (its publisher reconnected under new SSRCs, with no ICE-failed
    // to trip recovery) fires recoverSubscriber. Pruned on recover/re-offer/left.
    QHash<QString, SubscriberStallPolicy> m_subStall;
    // 2026-09-16 RCA D8 -- per-peer inbound packets-received stall watchdog for
    // peers the frame-stall watchdog cannot see (camera off): an unmuted,
    // connected subscriber whose RTP stopped is recovered. Same prune sites as
    // m_subStall. See core/SubscriberRxStallPolicy.h for the false-positive case.
    QHash<QString, SubscriberRxStallPolicy> m_subRxStall;
    // Per-peer ICE-"new" watchdog (core/SubscriberIceStallPolicy.h): a subscriber
    // handed an offer but never given a remote candidate. Ticked from onLoadTick;
    // its fire count must SURVIVE recoverSubscriber (it is the per-call cap), so
    // unlike m_subStall it is NOT pruned there -- only when the peer's subscriber
    // goes away for good (dropSubscriber / peer left / swept) and at teardown.
    QHash<QString, SubscriberIceStallPolicy> m_subIceStall;
    // The no-sound re-ask (core/SilentPeerReaskPolicy.h, as TalQ for Android
    // 0.13.7): a connected subscriber that brings no audio while the peer's
    // microphone is on. Per PEER, and like m_subIceStall NOT pruned by
    // recoverSubscriber or when a subscriber stops: its ask count and the time of
    // the last ask must outlive the subscriber it rebuilt, or the gaps never grow
    // (m_subscriberRecoveries resets on every connect). Forgotten when the peer
    // leaves or its session is dropped, on a signaling session reset, at teardown.
    QHash<QString, talq::SilentPeerReask> m_silentReask;
    // sessionId -> wall ms until which requestPeerStream sends nothing for that
    // peer: recoverSubscriber(askAfterMs) dropped its subscriber and its own timer
    // sends the request then. An expiry, never a bare flag, so an entry whose
    // timer never ran cannot swallow every later request for that peer.
    QHash<QString, qint64> m_offerHoldUntil;
    // Per-tile signal-quality glyph. updateCallStats() ticks each subscriber's
    // SignalQualityPolicy every 2 s alongside m_subStall, from
    // SubscribeWebrtcSrc::pollInboundRtp()'s windowed loss/jitter, and
    // publishes the committed level onto the matching CallParticipant. Pruned
    // in lockstep with m_subStall (same sites — recover/re-offer/left/teardown).
    QHash<QString, SignalQualityPolicy> m_signalQuality;
    // Sessions already logged as another device of our own account (applyOwnDeviceAudio), so
    // the line is written once per participant, not on every tick or re-subscribe. Per call:
    // cleared with the other subscriber state in stopAllPipelines.
    QSet<QString> m_ownDeviceSids;
    // Publisher outbound-RTP stall watchdog. updateCallStats() ticks it every
    // 2 s with the summed packets-sent; when the local publisher stops sending
    // while it should be (consent revoked but publisher ICE stuck "completed",
    // e.g. the peer left without a clean leave), it fires recoverPublisher --
    // stopping the "consent revoked" nicesink hot-loop that froze a peer's
    // laptop. Reset on each publisher (re)build + full call teardown.
    PublisherStallPolicy m_pubStall;
    QByteArray m_ringtoneData;  // backing buffer for the selected ring (SND_ASYNC reads from it)
    bool m_doNotDisturb = false;  // own status is DND -> incoming ring stays silent

    // #13: pre-answer self-preview pipeline. Standalone camera→appsink
    // pipeline that runs while an incoming VIDEO call rings, so the callee
    // sees themselves before answering. STRICTLY teardown-synchronous on
    // accept/decline (camera must be released before PublishPipeline
    // grabs it — otherwise Windows MF device contention breaks the call).
    GstElement *m_previewPipeline = nullptr;
    GstElement *m_previewAppsink  = nullptr;
    VideoFrameProvider *m_previewProvider = nullptr;
    void startIncomingCameraPreview();
    void stopIncomingCameraPreview();
    static GstFlowReturn onPreviewSample(GstAppSink *sink, gpointer userData);
    // Set by MainWindow at construction; used to look up the current call's
    // room type (1 = one-to-one) via isOneToOneCall().
    ConversationListModel *m_conversations = nullptr;
    QTimer m_glibTimer;  // shared GLib main context pump
    // A leave acked while a newer call of ours ran: the "In a call" revert waits for
    // that call's end (talq::planStatusRevertAtLeaveAck, callServerLeaveAcked).
    bool m_statusRevertOwed = false;

    CallState m_state = Idle;
    QString m_callToken;
    QString m_stunServer;
    QList<TurnServer> m_turnServers;
    // TURN host ranking and nearest-POP narrowing (TurnListPolicy.h).
    // probeNearestTurnAsync() RTT-probes each offered TURN host (UDP STUN
    // Binding); effectiveTurnServers() orders ALL hosts by the result, and every
    // pipeline budgets that to <= 8 libnice relays. A build made while the call
    // is Active, on a result younger than 20 s, keeps only the nearby hosts
    // (0.57.6, field: a client's media relayed through another region's POP).
    // Every other build -- the publisher (built in Connecting, rebuilt in
    // Reconnecting), a recovery rebuild, or once the probe has stopped
    // re-running -- gets every host: a
    // list narrowed to one POP trapped the call when that POP died (failure
    // model B4, 2026-09-16).
    // Host (lower-case) -> RTT ms, -1 = probed without an answer; absent = never
    // probed. Replaced whole when a probe completes, never cleared mid-probe.
    QHash<QString, int> m_turnRttByHost;
    QElapsedTimer m_turnRttAt;   // restarted when m_turnRttByHost lands; invalid = no result
    int  m_turnBestRttMs = -1;   // best measured TURN RTT (ms) from the probe; telemetry
    int  m_turnProbeGen = 0;   // bumped per probe so a stale timer can't clobber a newer one
    // updateCallStats() tick counter (2s/tick) gating the periodic TURN RTT
    // re-probe below -- see the comment at its use site for the interval choice.
    int  m_turnRttTick = 0;
    // selectedTurnLabel() cache. The label is read on the telemetry paint path
    // (~30 fps), so its host lists are rebuilt only when an input changes: the
    // TURN list (probeNearestTurnAsync() runs right after every assignment and
    // invalidates), a probe result (invalidates), or the signaling host.
    mutable QString m_turnLabelAll;         // every offered host, plan order
    mutable QString m_turnLabelNearby;      // the hosts a narrowed build keeps
    mutable QString m_turnLabelSignaling;   // signaling host both were built with
    mutable bool m_turnLabelValid = false;
    void probeNearestTurnAsync();
    // recoveryBuild: the pipeline replaces one that failed; it never narrows.
    QList<TurnServer> effectiveTurnServers(bool recoveryBuild = false) const;
    bool mayNarrowTurnServers(bool recoveryBuild) const;
    QString m_remoteSessionId;
    QString m_remotePeerName;
    QString m_remotePeerId;
    QString m_remotePeerClient;  // "TalQ/X.Y.Z" or empty for non-TalQ peers
    bool m_muted = false;
    bool m_cameraOn = false;
    // Set when the camera device fails to start mid-call; drives the
    // "Camera unavailable" UI. Reset at the start of every call and whenever
    // the user toggles the camera back on (a retry).
    bool m_cameraUnavailable = false;
    // Set when the mic can't be opened and the publisher fell back to silent
    // audio; drives the "microphone unavailable" banner. Reset at every call
    // and at every publisher (re)build: PublishPipeline::audioError re-raises
    // it synchronously inside start() if the mic still won't open, so a rebuild
    // that recovers the mic clears the banner and the peers' "audio off".
    bool m_micUnavailable = false;
    bool m_speaking = false;
    QTimer m_speakingGrace;
    // Camera grace-period auto-retry (backlog: MF 0xc00d36e6 first-enable
    // failure). mfvideosrc can throw a transient error the FIRST time a
    // device is opened for this call (still settling after a previous
    // session freed it / racing the Windows camera-privacy handshake) even
    // though the device is otherwise fine. Counts retries attempted for the
    // CURRENT enable attempt so we can bound them (see kCameraGraceMaxRetries
    // in CallManager.cpp) instead of either masking a genuinely broken
    // camera (unbounded retry) or flashing "unavailable" on a one-off
    // transient (zero retry). Reset at the start of every call, on a manual
    // toggle-on retry, and on a device-hotplug auto-resume — each is a fresh
    // attempt that deserves its own budget. Not reset on a successful grace
    // retry itself: cameraFirstFrameSeen() already gates that correctly (once
    // a frame has flowed, a LATER failure is never eligible for grace-retry
    // regardless of this counter's value).
    int m_cameraGraceRetries = 0;
    bool m_withVideo = false;
    int m_callDuration = 0;                 // legacy counter (kept; getter now uses m_callElapsed)
    QElapsedTimer m_callElapsed;            // 0.52.10 — call duration source of truth; survives reconnects
    double m_audioLevel = 0.0;
    QString m_callStats;
    QString m_statusDetail;
    bool m_callsAvailable = true;
    QString m_callsUnavailableReason;
    QString m_gpuAccelStatus;
    // Encode-capability class (drives the camera/screen caps) — from HW-encoder
    // presence + GPU model name + the user override, NOT the decode tier above.
    talq::GpuClass m_gpuClass = talq::GpuClass::Software;
    // detectGpuClass's hwEnc: a hardware H.264 encoder exists, is not probe-excluded, and the
    // software latch is off. Without it only the AlwaysFull override makes the class Capable.
    bool m_hwVideoEncoder = false;
    // Peak remote decoded height this call (see peerPeakRxHeight()). mutable:
    // accumulated lazily inside the const activeRxResolution() read path.
    mutable int m_peerPeakRxHeight = 0;
    // Cached measured send fps for the self-tile badge — written exactly once
    // per stats tick in updateCallStats() from the mutating
    // PublishPipeline::sendFps() drain; sendFps() getter above only reads this.
    // The [MEDIA] heartbeat prints it too (txFps=, onLoadTick), without draining.
    int m_sendFps = 0;
    void checkGStreamerPlugins();
    void detectGpuClass();   // (re)classify encode capability; re-run per call
    void updateCallStats();
    void setStatusDetail(const QString &detail) {
        if (m_statusDetail != detail) { m_statusDetail = detail; emit statusDetailChanged(); }
    }

    QTimer m_durationTimer;
    QTimer m_ringTimeout;
    // 2026-09-16 RCA D12 -- second-device ringing. A ring waits (bounded by
    // talq::kRingPrecheckMaxWaitMs) for GET call/{token} to show whether our own
    // user is already in the call elsewhere -- except an HPB-detected ring in the
    // room our signaling is joined to, which re-checks the HPB maps one turn
    // later instead. While ringing, the GET repeats every
    // talq::kRingingSelfCheckIntervalMs only while our signaling does not cover
    // the call's room (talq::planRingEvidence).
    struct RingPrecheck {
        QString token;           // "" = no pre-check waiting to ring
        QString callerName;
        QString peerSessionId;
        int     callFlag = 0;
        bool    restCheckAtRingStart = false;   // talq::RingEvidencePlan
    };
    RingPrecheck m_ringPrecheck;
    // Run `then` once the user's CURRENT status has been read and applied (see
    // setFreshStatusHook); at once when no hook is installed.
    void afterFreshStatus(std::function<void()> then);
    // False only when we can SEE that the caller has left the call (their
    // session's in-call flag is gone); true when unknown. For detections that
    // are replayed after a short wait.
    bool callerStillInCall(const QString &token, const QString &peerSessionId);
    FreshStatusHook m_freshStatusHook;
    // A "was Do Not Disturb really still on?" re-read is outstanding; one at a
    // time (detectIncomingCall).
    bool m_dndRecheckInFlight = false;
    int    m_ringPrecheckGen = 0;
    // The ring whose answered-elsewhere GET is still outstanding ("" = none).
    QString m_ringSelfCheckInFlightToken;
    QTimer m_ringPrecheckTimer;
    QTimer m_ringingSelfCheckTimer;
    QTimer m_statsTimer;
    // Publisher ICE "failed" means our send path to the MCU died (e.g. a
    // long-haul link revoking ICE consent). Never-drop recovery: NEVER
    // auto-drop. On "failed" we enter the Reconnecting state and arm this
    // single-shot timer with exponential backoff; each fire rebuilds the
    // publisher pipeline and re-offers to the MCU (reusing the cached
    // STUN/TURN so it works even while the network is still down). Only a
    // user Cancel/Leave, the peer leaving, or the room closing ends the
    // call. Any publisher ICE "connected"/"completed" cancels recovery and
    // returns us to Active.
    QTimer m_pubRetryTimer;
    // REST participant-poll backup (mobile/internal-signaling fallback). Owned
    // as a member + killed in stopAllPipelines so a re-entered call setup can't
    // leak the prior one (1.0 audit).
    QTimer *m_callPollTimer = nullptr;
    int    m_pubRetryAttempts   = 0;     // resets to 0 on ICE connected/completed
    // Serialize rebuilds (one at a time). 2026-09-16 RCA D8 (MT-13): a rebuild
    // whose offer was never answered used to block every later one forever; the
    // gate now stops blocking after talq::kPublisherRebuildDeadlineMs, and
    // m_pubRebuildDeadline actively re-arms recovery at that point (the stats
    // tick does not run while Reconnecting).
    talq::PublisherRebuildGate m_pubRebuild;
    QTimer m_pubRebuildDeadline;
    // A rebuild waiting to build (core/CallRecoveryPolicy.h
    // decidePublisherRebuildStep). m_sessionResetAtMs: a session reset whose
    // forced room re-join is not acked yet (0 = none). m_pubIceWaitSinceMs: when
    // this rebuild first found a STUN/TURN fetch in flight (0 = not waiting).
    qint64 m_sessionResetAtMs  = 0;
    qint64 m_pubIceWaitSinceMs = 0;
    int    m_pubLastWaitStep   = 0;      // last logged talq::PublisherRebuildStep (log once per wait)
    // The outbound-RTP stall watchdog tripped: the live publisher lost send
    // consent and hot-loops encoder + nicesink (PublisherStallPolicy.h). A
    // rebuild that has to wait stops that publisher instead of keeping it. Any
    // other publisher is kept while waiting: it owns the self-preview
    // (m_localVideoProvider) and the mic meter, and costs no more than a normal
    // call's capture + encode. Remote audio does NOT depend on it -- since
    // 0.52.4 every subscriber plays out through its own wasapi2sink and the AEC
    // reference is a WASAPI loopback capture (SubscribeWebrtcSrc.cpp audio pad,
    // PublishPipeline.cpp loopback reference; addFarEndPeer returns null).
    bool   m_pubSendLegStalled = false;
    // 2026-07-13 field incident — REST-evidence backstop (full RCA at the
    // noteRestPeerEvidence definition). An outgoing call's ONLY exit from
    // Outgoing was the HPB participants-update rising edge (inCall 0→N →
    // participantJoinedCall → adopt). On 3 consecutive field attempts the HPB
    // delivered updates containing ONLY OUR OWN session — the ANSWERED
    // callee never appeared in any signaling event — and the REST poll was
    // blind too (its NC→HPB translation maps are themselves HPB-fed), so the
    // caller rang out 60s → "No answer" against a callee stuck on
    // "connecting". The poll now hands unmapped in-call rows to
    // noteRestPeerEvidence(), which promotes Outgoing→Connecting on REST
    // evidence ALONE and defers the HPB sid until it finally resolves.
    // m_remoteSessionId stays HPB-only — the NC session id is a DIFFERENT id
    // space and must never be stored in it (everything downstream routes on
    // HPB sids); the pending NC sid lives here instead.
    void noteRestPeerEvidence(const QString &ncSid, const QString &displayName);
    QString m_pendingRestPeerNcSid;       // NC session id of the REST-proven peer (no HPB sid yet)
    qint64  m_restPeerEvidenceMs = 0;     // first REST proof of an in-call peer (ms epoch; 0 = none)
    qint64  m_restPeerLastSeenMs = 0;     // last poll tick that still saw a non-self in-call row
    bool    m_restPromoted = false;       // backstop promoted us out of Outgoing on REST alone
    bool    m_restBackstopWarned = false; // loud delivery-failure warning fired (once per call)
    // #bug3 -- peer-grace: a transient remote-1:1-peer inCall=0 (WiFi blip) or a
    // full session drop+rejoin under a NEW NC session id must NOT end the call.
    // Separate from m_pubRetryTimer -- both drive Reconnecting and can be live at
    // once (a link flap downs our publisher AND the peer). MCU path only.
    QTimer  m_peerGraceTimer;            // single-shot, armed on remote-peer-left
    bool    m_peerGraceActive = false;   // true while waiting for the peer to return
    QString m_remotePeerUserId;          // NC userId of the 1:1 peer (correlation key)
    QString m_graceLeftSid;              // the (now dead) session id the peer left under
    // #bug4 — multi-session 1:1 peer: the SAME user can hold several live
    // signaling sessions at once (desktop + phone + browser + a VPN half of a
    // reconnect). The 1:1 call is keyed on the peer USER; m_remoteSessionId is
    // merely the sibling we currently subscribe. Every in-call session id of
    // that user lives here so ONE device dropping does not end the call.
    QSet<QString> m_peerInCallSids;      // in-call sessions of m_remotePeerUserId
    // #bug4 — outgoing ring-out late-answer window: a multi-device callee often
    // answers seconds AFTER our 60s ring gave up (devices ring staggered). A
    // peer JOIN on this token inside the window re-joins our call as the answer
    // instead of ringing us as a fresh incoming call.
    QString   m_lastRingoutToken;
    QDateTime m_lastRingoutTime;
    bool      m_lastRingoutWithVideo = false;
    // 0.40.15 — sticky flag: publisher ICE has been seen at "connected"
    // or "completed" at some point. The iceStateChanged handler only
    // promotes Connecting→Active when the event fires WHILE m_state is
    // already Connecting; if publisher ICE finishes BEFORE the
    // participant-joined signal flips us into Connecting (the common
    // case when the SFU is fast and the callee is slow to accept), the
    // promotion is missed and we stick in Connecting until some later
    // event nudges us. setState() now consults this flag whenever it
    // transitions INTO Connecting and promotes immediately if it's
    // already been "connected". Reset on every fresh call attempt.
    bool m_pubIceConnectedSeen = false;
    bool m_joinedCall = false;
    bool m_userActionReady = false;

    QString m_lastDeclinedToken;
    QDateTime m_lastDeclinedTime;
    // A call we just TRIED to place that the server rejected (e.g. 5xx). Used
    // to (a) bound auto-retry of the call-join POST and (b) suppress the
    // phantom incoming-call re-ring the signaling echo would otherwise bounce
    // our own failed outgoing into. See joinCallOnServer / onIncomingCallDetected.
    QString m_lastOutgoingToken;
    QDateTime m_lastOutgoingTime;
    // The token of a call we just HUNG UP from. Suppresses the phantom incoming
    // re-ring caused by the peer's inCall flag flapping back to 7 during the
    // room-participant churn of teardown. See hangUp / onIncomingCallDetected.
    QString m_lastHangupToken;
    QDateTime m_lastHangupTime;
    // #79 -- the peer session(s) we were in a call with at hangup. A teardown
    // flap of any of these re-rings us AFTER we rejoin the viewed room, so it
    // arrives under a DIFFERENT room token than m_lastHangupToken and the
    // token-keyed cooldown above can't catch it. Guarded by session id instead.
    QSet<QString> m_lastHangupSids;
    // #77 -- last conversation we auto-replied "busy" to + when, so a caller who
    // keeps their call ringing doesn't get spammed with repeated replies.
    QString   m_lastBusyReplyToken;
    QDateTime m_lastBusyReplyTime;
    int m_callJoinAttempts = 0;
    static constexpr int kMaxCallJoinAttempts = 2;   // 2 quick retries, then inform
    int m_callRoomRejoins = 0;                        // forced room re-joins spent on this call's 404 (per call)
    static constexpr int kMaxCallRoomRejoins = 1;
    static constexpr int kRoomRejoinTimeoutMs = 15000;   // same bound as ensureSignalingRoomJoined
    static constexpr int kRoomLeaveWaitMs     = 3000;    // how long to wait for the leave ack before joining anyway
    QDateTime m_incomingTime;  // when incoming call was detected
    bool m_remoteVideoMuted = true;
    bool m_remoteAudioMuted = true;

    VideoFrameProvider *m_remoteVideoProvider = nullptr;
    VideoFrameProvider *m_localVideoProvider = nullptr;

    // Screen sharing
    ScreenSharePipeline *m_screenSharePipeline = nullptr;
    QPointer<ShareOverlay> m_shareOverlay;   // #72 coloured monitor border (monitor shares)
    bool m_screenSharing = false;
    bool m_softwareEncoderNotified = false;  // once-per-call guard for softwareVideoEncoderNotice
    bool m_hwDecodeFallbackDone = false;     // B4 — one-shot guard for the d3d11 decode-fault fallback
    bool m_resubscribeOnActive = false;      // A2 fix — replay subscriber re-request on the next Active
    bool m_resyncCallFlagsOnActive = false;  // the advertised mic state changed during a publisher build — PUT the corrected in-call flags on the next Active
    QHash<QString,int> m_neverDecodedRecoveries;  // D2 fix — bounded never-decoded rebuilds per sid
    QString m_videoQualityNotice;            // 0.52.5 — "" = full quality; else the sender chip text
    void setVideoQualityNotice(const QString &text);   // emits videoQualityNoticeChanged() on change
    QString m_screenShareSid;
    // Reset (restart()) whenever WE send an unshareScreen. A peer discovers an
    // ongoing screen share ONLY from the publisher's one-shot sendoffer (there
    // is no screen-share flag to poll) — so when a re-share starts within the
    // server's reap window of a prior unshare, that single sendoffer races the
    // still-closing publisher slot and is dropped, leaving the peer stuck on
    // "starting share…". Used to gate a few targeted sendoffer re-asserts after
    // a quick stop→re-share so the peer re-discovers the share once the reap
    // completes — without the user having to wait. See dispatchScreenSendoffer().
    QElapsedTimer m_lastUnshareTimer;
    // (Re)announce an active screen share to every current peer via sendoffer.
    void dispatchScreenSendoffer();
    // Set during stopScreenShare()'s 50-iteration GLib flush. Used by
    // publisher-ICE-failed handler to suppress recovery-counter bumps
    // and hangUp() while the screen pipeline teardown perturbs the
    // shared signaling agent. A non-main-stream failure must never drop
    // the call (#138 / user-stated policy).
    bool m_screenShareTearingDown = false;
    // Remembered share target so a quality change can re-share the SAME
    // screen/window without re-prompting.
    int m_ssMonitorIndex = 0;
    quintptr m_ssWindowHandle = 0;
    int m_ssQuality = 1;   // 0=720p 1=1080p 2=1440p 3=Native (persisted; default 1080p —
                           // kept in lockstep with the QSettings fallbacks in
                           // buildAndStartSharePipeline and SharePickerDialog)
    // Presentation mode for the ACTIVE share only: lifts the 1080p/15 clamp back
    // to the user's stored level at 30 fps. Never persisted — ticking it does
    // not change Video/screenShareQuality. See talq::shareQualityFor.
    bool m_ssPresentation = false;
    // #reshare-hw-collision — build the NEXT share pipeline with the software
    // x264 encoder. Set by the confirm-timeout Retry (the attempt produced no
    // outbound RTP; on HW boxes the dominant cause is a collision with the
    // prior share's still-freeing qsv/mf encoder session); cleared on each
    // fresh user start. buildAndStartSharePipeline() additionally forces
    // software on its own when starting inside the HW-encoder release window
    // of a recent unshare, so the FIRST attempt succeeds — no retry, no
    // per-retry sid churn for the server to reject.
    bool m_ssForceSwEncoder = false;
    // #share-reliability — start/confirm/retry. A share is "confirmed" only
    // once ICE is connected AND outbound RTP is flowing (the SDP answer is not
    // proof); if that doesn't arrive within m_shareConfirmTimer the policy tears
    // down and retries a fresh pipeline (bounded), and a start requested while a
    // prior share is still releasing its capture device is queued until
    // ScreenSharePipeline::released(). Pure logic lives in ShareStartPolicy.
    ShareStartPolicy m_sharePolicy;
    QTimer m_shareConfirmTimer;
    bool m_shareConfirmArmed = false;
    QTimer m_cameraApplyTimer;   // D3 — coalesce fast camera-toggle mashing
    // #155 -- switching microphone, speaker or camera during a call. A pick
    // (call-window menu, Settings, or a hotplug re-applying the saved pick) arms
    // this timer; applyDeviceSelection() then compares the selection with what
    // the live call was built with, so only the device that really changed
    // moves, a burst of picks collapses into the last one, and a rescan that
    // lands on the same device costs nothing. Re-armed on every entry to
    // Active, so a pick made while ringing, connecting or mid-rebuild still
    // lands once the call is up.
    QTimer m_deviceSwitchTimer;
    void applyDeviceSelection();
    // The camera the selection opens, by display name: the list is merged by
    // name, and an index moves when a hotplug reorders it. "System default" is
    // one fixed key, whatever camera the rescanned list puts first.
    QString selectedCameraKey() const;
    // The output endpoint a pipeline built during the call plays on (or uses
    // as the echo reference): the one every running pipeline already uses,
    // not the newest pick. A pick still waiting on the timer then moves them
    // all at once, so playback can never split from the echo reference.
    QString outputDeviceForNewPipeline();
    QString m_liveMicId;                 // mic id the live publisher was started with
    QString m_liveCameraKey;             // camera the live publisher opens (selectedCameraKey())
    bool    m_liveCameraOpened = false;  // camera wanted on during this publisher's life
    QString m_liveOutputId;              // output endpoint of every running pipeline
    bool    m_liveOutputKnown = false;   // m_liveOutputId is set for this call
    QString m_failedOutputId;            // an endpoint that failed to open after a switch, this call
    bool    m_switchingDevice = false;   // isSwitchingDevice()
    // 1.0.7 -- an in-place mic switch failed on the live publisher: the next
    // applyDeviceSelection() rebuilds it even though m_liveMicId already names
    // the pick. Cleared by every publisher build (it reads the selection).
    bool    m_micNeedsRebuild = false;
    // #81 -- intent watchdog. Armed when the user turns the camera ON; if no
    // self-frame arrives before it fires, the enable silently no-op'd (e.g.
    // enableCamera() early-returned on a stale m_cameraEnabled with the source
    // already dead) so nothing is watching. Forces one real disable->enable to
    // clear the stale state + re-arm PublishPipeline's own frame watchdog, which
    // then drives the existing cameraError -> "Camera unavailable" notice.
    QTimer m_cameraIntentTimer;
    bool m_shareRetryTeardown = false;   // a stop() in flight is a retry, not a user stop
    void buildAndStartSharePipeline(int monitorIndex, quintptr windowHandle);
    // Resolve the screen-share encode cap for a quality level via
    // talq::screenShareCap (core/ShareCapPolicy.h) and log whichever clamps
    // bit (GPU tier / software encoder). Shared by the share build AND the
    // LIVE re-cap so the two can never diverge again.
    talq::ShareCap screenShareCapForLevel(int level, bool forceSwEncoder) const;
    // Drop OUR camera to a single LOW layer whenever ANY screen share is active
    // in the call — ours OR a remote peer's. While the room is focused on a
    // shared screen the cameras are just small PIPs, so this frees encode load
    // on every sender AND decode load on every receiver (the sharer, already
    // maxed encoding the screen, then only decodes a 180p peer camera). Driven
    // by (m_screenSharing || !m_screenSubscribers.isEmpty()); recomputed
    // explicitly at every point the active-share set changes (local share
    // start/stop, remote add via the screen-offer handler, remote remove via
    // removeScreenSubscriber, publisher rebuild).
    void updateCameraSuppression();
    // Keep the machine awake while a call is up, and the screen on while the
    // camera or a share is in use. Call wherever call/camera/share state moves.
    void updatePowerInhibit();
    // Tear down the screen subscriber for `sessionId` (no-op if none): stop +
    // delete its pipeline, drop it from m_screenSubscribers, unbind the rendered
    // screen provider if it was this peer's, and re-evaluate camera suppression
    // so a vanished/zombie sharer can't pin our camera to a single LOW layer.
    void removeScreenSubscriber(const QString &sessionId);
    void onShareConfirmed();
    void onShareConfirmTimeout();
    void onSharePipelineReleased();
    VideoFrameProvider *m_remoteScreenProvider = nullptr;
    QHash<QString, SubscribePipeline*> m_screenSubscribers;
    // Per-screen-subscriber FRAME-liveness (sampled every ~2s in updateCallStats),
    // feeding the redundant-re-assert guard in the screen offer handler.
    // m_screenSubFrameMark = last decoded frameCount seen; m_screenSubStallTicks =
    // consecutive ~2s stats ticks with NO new frame (0 = decoding right now, high =
    // black/dead). A re-assert is suppressed (no flap) ONLY while the sub is
    // genuinely decoding; a dead one (lost unshareScreen / MCU publisher-slot
    // replaced — its ICE stays "connected" so no failed edge ever fires) goes stale
    // here and is then rebuilt by the next re-offer. ICE state is NOT a reliable
    // liveness signal in MCU mode.
    QHash<QString,int> m_screenSubFrameMark;
    QHash<QString,int> m_screenSubStallTicks;
    // 0.52.15 — anti-thrash startup grace. Wall-clock (ms since epoch) when each
    // screen sub was (re)built. A sub that has NEVER decoded (m_screenSubFrameMark
    // == 0) and is younger than kScreenSubStartupGraceMs is still negotiating /
    // pulling its first keyframe (~2-5s on a re-share). The publisher's reap-race
    // re-assert (+5/+11s) must NOT tear it down or it can never reach "live" → the
    // infinite ~6s rebuild loop that stranded a re-shared screen on "Starting"
    // (Kalin↔tester A 0.52.14). Kept in lockstep with the two maps above (cleared
    // everywhere they are; re-stamped only after a successful start()).
    QHash<QString,qint64> m_screenSubBuiltMs;
    static constexpr qint64 kScreenSubStartupGraceMs = 8000;
    // 0.52.17 — last ICE state each screen sub reported. The wall-clock grace above
    // is SHORTER than the publisher's +11s reap-race re-assert, so a sub that reaches
    // ICE "checking" early (FIX 2's candidate queue makes that sooner) and STAYS there
    // — exactly tester A's 0.52.16 failure — would age out of the grace and be torn down
    // mid-pairing by the +11s rebuild. A sub actively PROGRESSING ICE (checking/
    // connected/completed, frameMark==0) must be protected from a redundant-re-offer
    // rebuild regardless of wall-clock; this map drives that check. Lockstep with the
    // maps above (cleared everywhere they are).
    QHash<QString,QString> m_screenSubIceState;
    // Upper bound on the icePairing rebuild-protection (must exceed the publisher's
    // +11s reap-race horizon, measured from the last ICE-progress re-stamp). A sub
    // genuinely WEDGED in "checking" (e.g. a lost unshareScreen with no
    // removeScreenSubscriber) falls through to rebuild after this instead of being held
    // until ICE reports "failed". 20s > 11s + margin.
    static constexpr qint64 kScreenSubIceProgressGraceMs = 20000;
    // 0.57.22 — post-ICE keyframe budget. Wall-clock (ms since epoch) when each
    // screen sub FIRST reached ICE "completed" (stamped once in the iceStateChanged
    // handler; lockstep-cleared with the maps above). "Completed" is the END of
    // pairing, not progress toward it: from that moment the ONLY thing outstanding
    // is the first keyframe (~1-2s normally — MCU auto-PLI + our build PLIs). A sub
    // still frameMark==0 past this budget is keyframe-STARVED (reaped MCU slot /
    // lost PLI), and the publisher's +5/+11s reap-race re-assert must be allowed to
    // REBUILD it — holding it for the full ICE-progress grace ignored the very
    // re-offers that would have fixed it (field: completed at +2s, no frame ever,
    // +9s re-offer ignored, sharer gave up → viewer stranded). Within the budget we
    // still re-PLI + ignore, so a keyframe merely in flight is never torn down.
    QHash<QString,qint64> m_screenSubCompletedMs;
    static constexpr qint64 kScreenSubKeyframeBudgetMs = 3500;
    // Screen-subscriber ICE-failed auto-retry (backlog): a cross-region screen
    // share whose subscriber ICE reaches "failed" previously just sat there —
    // nothing proactively asked for a fresh offer, since the publisher's own
    // reap-race re-assert only fires during an actual re-share. The underlying
    // transport race is proven probabilistic (a fresh attempt often succeeds),
    // so request a new offer ourselves, bounded by this count per session —
    // reset once a frame actually decodes (see updateCallStats()) so a LATER
    // failure after a genuinely healthy period gets its own fresh budget.
    QHash<QString,int> m_screenSubFailRetries;
    static constexpr int kScreenSubFailMaxRetries = 4;

    // Offers received before ICE servers are usable (P3 race guard). At most ONE
    // per (peer, roomType) -- the newest; parking fulfils that peer's
    // requestoffer (2026-09-16 offer storm, see core/SubscribeOfferPolicy.h).
    talq::ParkedOfferQueue<QString> m_parkedOffers;
    void processPendingOffers();
    // Trickle-ICE early candidates: the MCU sends a subscriber's remote
    // candidates together with (or just before) its offer, which can land
    // ~100ms before onOfferReceived has built the SubscribeWebrtcSrc. Buffer
    // them and flush when the subscriber is created -- otherwise the
    // subscriber starts with ZERO remote candidates and ICE never leaves "new"
    // ("waiting for video"). The official client queues. Keyed by (peer, MCU
    // sid), not by peer: a per-peer queue flushed 8 handles' candidates into
    // one stale subscriber on 2026-09-16 (RCA D6).
    struct PendingIceCandidate { QString candidate; int mline; QString mid; };
    talq::SubscriberCandidateRouter<QString, PendingIceCandidate> m_subCandidates;
    // Sessions that LEFT the room (dead sids): never requestoffer them until the
    // same sid re-enters (field 2026-09-16: 17 requests to a crashed session).
    talq::DepartedSessions<QString> m_departedSids;
    // Screen-share equivalent of m_subCandidates. The SCREEN candidate
    // router (handleScreenOffer's sibling in candidateReceived) had NO queue,
    // unlike the camera path above: a screen subscriber's remote candidates that
    // the MCU trickles with/just before its offer were DROPPED if they landed
    // before the screen-offer handler built the SubscribePipeline, so the fresh
    // sub started candidate-starved -> ICE never left "new"/"checking" -> the
    // re-share stuck on "Starting your share" (Kalin<->tester A 0.52.16, frame-by-
    // frame in the receiver log). Queue per remote session; the screen-offer
    // handler flushes into the sub right before setRemoteOffer (same contract as
    // the camera path). Cleared in lockstep with m_screenSubscribers.
    QHash<QString, QVector<PendingIceCandidate>> m_pendingScreenSubCandidates;

    // requestoffer retry (upstream resends ~every 8s until the offer lands)
    QSet<QString> m_pendingRequestOffers;
    QHash<QString, int> m_requestOfferAttempts;
    // 0.52.7 — per-sid count of consecutive "not_allowed" requestoffer rejections.
    // A persistently-rejected sid is escalated from blind requestoffer resends to a
    // full recoverSubscriber rebuild (the bare resend can never escape a stale/
    // un-offerable publisher slot). Cleared whenever a real offer lands / a rebuild
    // starts / the call tears down — in lockstep with m_requestOfferAttempts.
    QHash<QString, int> m_requestOfferRejections;
    QTimer m_requestOfferRetry;
};
