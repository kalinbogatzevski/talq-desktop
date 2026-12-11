#pragma once

#include <gst/gst.h>
#include <QByteArray>
#include <QtGlobal>
#include <atomic>
#include <memory>
#include <mutex>

// Keyframe requests driven by packet loss, shared by the two video receivers: the camera
// subscriber (SubscribeWebrtcSrc) and the screen-share subscriber (SubscribePipeline).
//
// The rules (throttle, back-off, pause while the loss is continuous, the follow-up that asks
// again until a whole keyframe has come through, learning the sender's own keyframe period)
// are written down ONCE, above onDepayEvent in SubscribeWebrtcSrc.cpp, and implemented there.
// This header only lets the second receiver use the same code: it owns nothing and decides
// nothing of its own.
//
// How a receiver uses it:
//   1. start(): make a fresh cell (a stopped cell never restarts), set its tag and log prefix,
//      then watchVideoDepayloaders(pipeline, cell) BEFORE the pipeline goes to PLAYING, so the
//      depayloader that decodebin/decodebin3 plugs later is seen. Keep the returned handler id.
//   2. Every 2 s on the main thread: followUpLoss(*cell).
//   3. Every keyframe request it sends by other means: noteKeyframeRequested(...).
//   4. cleanup(): cell->stopped = true FIRST, then disconnect the handler id from the pipeline.

namespace talq {

// Shared with the streaming threads that see the jitterbuffer's packet-lost events: the
// deep-element-added handler and the depayloader pad probes each hold their own shared_ptr and
// never touch the receiver object, so a teardown that overtakes them is harmless.
// Two request times: the throttle counts from lastPliUs, which the other keyframe requests
// (ICE-connected, the watchdogs) stamp too; the back-off and the pause count only from
// lastLossPliUs, so one of those requests never ratchets the gap.
// Keyframe follow-up ("Following a request up" in SubscribeWebrtcSrc.cpp): a second probe on
// the depayloader's src pad notes every keyframe that came through whole, and the 2 s tick
// asks again while a loss is still newer than the last whole keyframe.
struct LossPliCell {
    LossPliCell()  { g_weak_ref_init(&depaySink, nullptr); }
    ~LossPliCell() { g_weak_ref_clear(&depaySink); }
    LossPliCell(const LossPliCell &) = delete;
    LossPliCell &operator=(const LossPliCell &) = delete;
    std::atomic<bool>    stopped{false};    // set first thing in cleanup(); the callbacks then do nothing
    std::atomic<quint64> plis{0};           // loss requests sent (one "keyframe request #N" line each)
    std::atomic<quint64> skipped{0};        // loss requests held back while paused
    QByteArray           tag;               // log prefix (remote session id); set before PLAYING, then read-only
    QByteArray           logPrefix{"[RXKEY] "}; // the tag of every request line; set before PLAYING, then read-only
    QByteArray           owner{"SubscribeWebrtcSrc"}; // names the receiver in the "watching <depayloader>" line; same rule
    std::mutex           mx;                // guards the throttle state below
    qint64               lastPliUs     = 0; // last keyframe request of any kind, or paused tick; 0 = none yet
    qint64               lastLossPliUs = 0; // last loss request, or paused tick; 0 = none yet
    qint64               lastLossUs    = 0; // monotonic time of the last loss event; 0 = none yet
    int                  gapMs      = 1500; // back-off step, 1500..8000 ms; the gap used is at least 1500 ms per remote peer
    bool                 paused    = false; // loss continuous at 8000 ms: held back until the loss stops (a whole gap without loss, or the 10 s reset)
    qint64               lastReqUs     = 0; // last keyframe request really SENT, of any kind (lastPliUs without the paused ticks)
    qint64               lastKeyUs     = 0; // start of the last keyframe that came out of the depayloader whole; 0 = none yet
    qint64               awaitUs       = 0; // last loss-driven request not yet answered by a whole keyframe; 0 = none
    quint64              awaitN        = 0; // its "keyframe request #N" number
    int                  tickTries     = 0; // requests the tick has made since the last whole keyframe, at most 3
    // The keyframe now passing the depayloader. Atomics, not under mx: the src-pad probe
    // reads keyOpenUs on every buffer and must not take a lock there.
    std::atomic<qint64>  keyOpenUs{0};      // when its first IDR slice came out; 0 = no keyframe open
    std::atomic<bool>    keyHit{false};     // it lost a packet, or began below its first slice: not a repair
    // Does the sender send keyframes on its own? ("The sender's own keyframes" in SubscribeWebrtcSrc.cpp.) Under mx.
    qint64               lastKeyAnyUs  = 0; // start of the last keyframe that came out, whole or damaged; 0 = none yet
    qint64               cleanGapUs    = 0; // the last gap between two keyframes with no request of ours in it; 0 = none
    qint64               periodUs      = 0; // learned: two such gaps in a row agreed within 25%; 0 = not (or no longer) known
    qint64               heldLossUs    = 0; // the lastLossUs the "follow-up held back" line was logged for, once per loss
    // The depayloader's sink pad, for the tick's request (main thread). Weak: the pad
    // belongs to decodebin and may go at any time; g_weak_ref_get is thread-safe.
    GWeakRef             depaySink;
};

namespace losspli {

// Connects "deep-element-added" on `pipeline` so that every H.264 or VP8 depayloader added
// anywhere below it gets the loss probe (its sink pad) and the keyframe probe (its src pad).
// The handler holds its own shared_ptr to the cell. Returns the handler id (0 on failure).
gulong watchVideoDepayloaders(GstElement *pipeline, const std::shared_ptr<LossPliCell> &cell);

// The follow-up request: asks again while a loss is newer than the last whole keyframe.
// Main thread, every 2 s.
void followUpLoss(LossPliCell &cell);

// A keyframe request sent outside the loss path at monotonic time atUs (g_get_monotonic_time).
// holdLossRequests = true: a loss right after it does not ask again (lastPliUs, the throttle).
// false: only the follow-up and the period learning count it (lastReqUs). Use false for a
// request that repeats on a fixed timer: stamping the throttle every few seconds would keep the
// loss path shut whenever its gap is longer than the timer's period. Any thread.
void noteKeyframeRequested(LossPliCell &cell, qint64 atUs, bool holdLossRequests = true);

} // namespace losspli
} // namespace talq
