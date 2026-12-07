#pragma once

#include <cstdint>

// SilentPeerReaskPolicy -- pure decision: ask for a peer's stream again when its
// CONNECTED subscriber brings no sound while the peer's microphone is on. Ported
// from TalQ for Android 0.13.7 (CallSession.receivedSound, 2026-12-03).
//
// Why: a sender that publishes anew (a new publisher session, e.g. a phone that
// moved between Wi-Fi and mobile data) leaves everyone who receives the old one
// on a stream the media server has closed, and nothing tells them; ICE can stay
// connected. Seen live on Android: a call silent one way until it was hung up.
// The desktop watchdogs before this did not cover all of it:
//  - SubscriberStallPolicy counts decoded VIDEO frames: a camera-off peer is unseen;
//  - SubscriberRxStallPolicy sums audio AND video packets (video that still flows
//    hides a dead audio leg) and ignores a subscriber that never received any.
// This one counts AUDIO packets only, and also judges a subscriber that never
// brought sound.
//
// The rules (Android's, at desktop's 2 s stats tick):
//  - silence = no audio packet over kSilentReplies FRESH get-stats replies in a
//    row: 8 s measured (Android: its 5 s window plus 2 s held = 7 s). The reply
//    is read one tick after it was asked for, so the ask comes 10-12 s after the
//    last packet. A tick without a new reply measured nothing and is not a flat
//    tick: the stats cell is a cache, so a stalled main thread or a slow
//    get-stats is not silence. 4 and not 3 (6 s, nearer Android's 7 s) on
//    purpose: a false ask rebuilds a healthy peer. A camera-on peer whose whole
//    stream died is therefore still rebuilt first by the frame-stall watchdog
//    (8-10 s, request at once), as before; this one adds a dead AUDIO leg under
//    flowing video, a camera-off peer, and a subscriber that never had sound.
//  - a reply that cannot say which streams are audio ("kind" missing) measures
//    nothing either: "no audio entry" must never read as "no sound".
//  - it counts only once the peer's microphone has been on, and the subscriber
//    connected, for kSilentCountsAfterMs each (a sender may send nothing while
//    muted, and a fresh subscriber needs a moment).
//  - then ask again, at most kSilentReaskMax times, each ask no sooner than
//    kSilentReaskGapsMs[n] after the one before (0, 10, 20, 40, 60 s). Sound
//    coming back (audio packets advancing) resets the count.
//  - the caller drops the old subscriber at once and sends the request
//    kSilentReaskDelayMs later: the server must let go of the old subscriber
//    first, or it may hand the request to that one again.
//  - ticks more than kSilentTickGapMs apart (the stats tick only runs while the
//    call is Active) start the stamps over: a stamp is only as good as the ticks
//    that saw it.
//
// One instance per PEER (session id), kept across subscriber rebuilds: the
// count and the time of the last ask must outlive the subscriber they rebuilt,
// or the gaps would never grow. The caller forgets it when the peer leaves, its
// session is dropped, the signaling session resets, and at teardown.
//
// Pure logic (no Qt, no GStreamer) -- see tests/silent_peer_reask_policy_test.cpp.

namespace talq {

constexpr int     kSilentReplies       = 4;      // fresh flat replies, 2 s apart
constexpr int64_t kSilentCountsAfterMs = 7000;   // microphone on and connected this long
constexpr int64_t kSilentReaskGapsMs[] = { 0, 10000, 20000, 40000, 60000 };
constexpr int     kSilentReaskMax      = int(sizeof(kSilentReaskGapsMs) / sizeof(kSilentReaskGapsMs[0]));
constexpr int     kSilentReaskDelayMs  = 1500;   // old subscriber dropped -> request sent
constexpr int64_t kSilentTickGapMs     = 6000;   // three missed 2 s ticks

struct SilentPeerTick {
    int64_t  nowMs = 0;
    uint64_t replies = 0;          // get-stats replies parsed so far by this subscriber
    bool     audioKnown = false;   // the latest reply named the kind of its streams
    uint64_t audioPackets = 0;     // audio packets-received in the latest reply
    bool     connected = false;    // the subscriber is connected
    bool     micOn = false;        // the peer says its microphone is on
    bool     reofferPending = false; // a request for this peer's stream is already out
};

class SilentPeerReask {
public:
    // One call per stats tick for this peer's subscriber. True when its stream
    // should be asked for again now; the ask is counted here.
    bool onTick(const SilentPeerTick &t)
    {
        if (m_lastTickMs != 0 && t.nowMs - m_lastTickMs > kSilentTickGapMs) {
            rebaseline();
            m_connectedAtMs = 0;
            m_micOnAtMs = 0;
        }
        m_lastTickMs = t.nowMs;
        if (!t.micOn) m_micOnAtMs = 0;
        else if (m_micOnAtMs == 0) m_micOnAtMs = t.nowMs;

        if (!t.connected || t.reofferPending) {
            m_connectedAtMs = 0;
            rebaseline();
            return false;
        }
        if (m_connectedAtMs == 0) m_connectedAtMs = t.nowMs;

        if (!t.audioKnown) { rebaseline(); return false; }
        // A new subscriber (its counters start again) or a counter that went
        // back: baseline only.
        if (t.replies < m_lastReplies || (m_hasPrev && t.audioPackets < m_prev)) {
            rebaseline();
            m_lastReplies = t.replies;
            m_prev = t.audioPackets;
            m_hasPrev = true;
            return false;
        }
        if (t.replies == m_lastReplies) return false;   // nothing new measured
        m_lastReplies = t.replies;
        if (!m_hasPrev) {
            m_prev = t.audioPackets;
            m_hasPrev = true;
            m_flat = 0;
            return false;
        }
        if (t.audioPackets > m_prev) {   // sound arrives
            m_prev = t.audioPackets;
            m_flat = 0;
            m_asks = 0;
            return false;
        }
        ++m_flat;

        if (m_micOnAtMs == 0 || m_flat < kSilentReplies) return false;
        const int64_t since = m_micOnAtMs > m_connectedAtMs ? m_micOnAtMs : m_connectedAtMs;
        if (t.nowMs - since < kSilentCountsAfterMs) return false;
        if (m_asks >= kSilentReaskMax) return false;
        if (m_asks > 0 && t.nowMs - m_lastAskMs < kSilentReaskGapsMs[m_asks]) return false;
        ++m_asks;
        m_lastAskMs = t.nowMs;
        rebaseline();
        return true;
    }

    int asks() const { return m_asks; }

private:
    void rebaseline() { m_hasPrev = false; m_prev = 0; m_flat = 0; }

    int64_t  m_lastTickMs = 0;
    int64_t  m_connectedAtMs = 0;  // first tick seen connected; 0 = not now
    int64_t  m_micOnAtMs = 0;      // first tick seen with the microphone on; 0 = not now
    uint64_t m_lastReplies = 0;
    bool     m_hasPrev = false;
    uint64_t m_prev = 0;           // audio packets at the last fresh reply
    int      m_flat = 0;           // fresh replies in a row without a new audio packet
    int      m_asks = 0;           // asks since sound last came
    int64_t  m_lastAskMs = 0;
};

} // namespace talq
