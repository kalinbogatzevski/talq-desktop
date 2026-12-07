#pragma once

// RingPrebuildPolicy -- #130 part 2: while an incoming call rings, build the
// publisher with the microphone only, so that Answer has nothing left to build.
// Pure, no Qt: tests/ring_prebuild_policy_test.cpp. CallManager owns the state and
// the side effects (maybeStartRingPrebuild, judgeRingPrebuildAtAnswer,
// adoptRingPrebuild, releaseHeldPublisher, dropPublisher).
//
// What it does:
//  - The build waits until the ring window has been shown and had a moment to
//    paint, CallWarmup has loaded the call's plugins (a build that starts during
//    that load waits on GStreamer's plugin lock, on the UI thread, for seconds on
//    the first call after launch), and this ring's own STUN/TURN fetch has landed.
//    The build itself still runs on the UI thread: PublishPipeline is a QObject
//    whose timers belong to that thread. A click on Answer or Decline that lands
//    during the build is handled the moment it returns.
//  - Microphone only: a video call's ring preview holds the camera, and Media
//    Foundation lets one source open a camera at a time. The camera joins at
//    Answer, after acceptCall has stopped the preview, the way a camera turned on
//    mid-call does (enableCamera on the running publisher: its video m-line and
//    encoders exist from the start, so no new offer is needed).
//  - Nothing reaches the server before Answer. The offer and the ICE candidates
//    are held, and go out on the gate the answer path's early offer waits for
//    (EarlyOfferPolicy.h): answered, the join POST sent, our session acked in the
//    call's room. It is built muted (pub-volume, right after the source) and
//    unmuted at Answer, so what its chain still holds when the offer goes out is
//    silence, never sound from before the user answered. A failure of the
//    pre-build never ends the ring: it is dropped and Answer builds as before
//    (#130 part 1). Past kRingPrebuildMaxAgeMs it is dropped too, still ringing.
//  - Every end of the ring without Answer drops it and closes the microphone:
//    declined (at once, not after the leave round trip), missed, cancelled by the
//    caller, answered on another device (all through teardown), and a second call
//    ringing in.
//
// Why a pre-build older than kRingPrebuildMaxAgeMs is dropped at Answer: until the
// answer brings remote candidates libnice has no candidate pairs, and it starts the
// keepalive timer that keeps server-reflexive candidates alive only from the code
// that adds pairs (agent/conncheck.c, priv_schedule_next; read 2026-12-07); a TURN
// allocation is refreshed only near the end of its lifetime. So nothing keeps the
// NAT bindings behind our gathered candidates alive while the call rings, and a
// Linux-based home router forgets a UDP flow that saw one request and one reply
// after 30 s by default (nf_conntrack_udp_timeout). With the MCU on a public
// address our own connectivity checks open fresh bindings, so a stale candidate
// rarely matters; the cap is the safe side, not a measured need.
//
// Never on a Bluetooth microphone (release review, 2026-12-07). Opening a classic
// Bluetooth headset's capture endpoint makes Windows switch the headset from A2DP to
// the Hands-Free profile (HFP): music goes mono and narrow-band, the ringtone with it,
// for as long as the endpoint is open. A ring that is never answered must not do that.
// So when the ring starts, CallManager looks, off the UI thread, at the endpoint the
// build would open (talq::describeCaptureEndpoint, AudioDeviceLog.h: the selected mic,
// or the default console capture endpoint, as wasapi2src picks it) and reads its bus
// (PKEY_Device_EnumeratorName) and its container (PKEY_Device_ContainerId, the physical
// device it belongs to); classifyRingCapture below decides. The bus alone is not
// enough: with Bluetooth audio offload (Intel Smart Sound Technology, on the owner's own
// laptop) the Hands-Free endpoint's bus is INTELAUDIO, like the built-in microphone, and
// only its container, the headset's, tells them apart. The form factor does not either:
// that laptop's built-in array and a phone's Hands-Free endpoint both read Microphone.
// The pre-build stays for a microphone that is built in or on a jack of the PC (the PC's
// own container) and for a USB one. Refused, and opened at Answer as before #130 part 2:
// a Bluetooth bus, any other endpoint that belongs to another device (a non-USB external
// microphone loses the pre-build with the Bluetooth ones: the safe side), and an
// endpoint Windows does not give as active or whose container cannot be read.
// The build itself takes no microphone fallback (PublishPipeline::setNoMicFallback, code
// review 2026-12-07): a selected mic that does not open fails it, where a build at Answer
// falls back to the system default (never looked at, and possibly a headset) and then to
// the silent source; the pre-build is dropped and Answer builds with those fallbacks.
// Not covered: a Bluetooth headset behind its own USB dongle reports bus USB and keeps
// the pre-build; a virtual microphone that wraps a Bluetooth one is judged by its own
// endpoint (not seen which container such drivers report); the microphone selected in
// Settings between the look and the build is opened without a look; the default can
// change between the look and the build, or while the pre-build is held (wasapi2 opens
// the default through Windows' automatic stream routing, gstwasapi2rbuf.cpp, which may
// follow a new default), with no second look; only the microphone is judged, not the output endpoint the build's echo
// canceller opens (a Hands-Free output picked as the speaker is not checked); the
// PC-container rule was seen on one machine (KALIN-YOGA9i, with no headset connected);
// and on any allowed mic the Windows "microphone in use" mark still shows while the
// call rings.
//
// TALQ_NO_EARLY_OFFER=1 turns this off with the rest of #130 (the old order);
// TALQ_NO_RING_PREBUILD=1 turns off only this part.

#include <cstdint>

namespace talq {

constexpr int     kRingPrebuildSettleMs = 400;    // from the ring's start: the ring window paints first
constexpr int     kRingPrebuildPollMs   = 250;    // re-check while waiting (warm-up, STUN/TURN)
constexpr int64_t kRingPrebuildMaxAgeMs = 25000;  // older at Answer: dropped, the answer path builds

struct RingPrebuildInputs {
    bool    enabled = true;            // neither TALQ_NO_EARLY_OFFER nor TALQ_NO_RING_PREBUILD is set
    bool    ringing = false;           // state Incoming, the ring this check was scheduled for
    bool    ringUiShown = false;       // the call window took the ring (setUserActionReady)
    int64_t ringAgeMs = 0;             // since the ring started
    bool    warmupDone = false;        // CallWarmup finished loading the call's plugins
    bool    iceFetchedForRing = false; // this ring's own STUN/TURN fetch landed (not an older list)
    bool    publisherExists = false;   // never a second one
    bool    blocked = false;           // this ring already lost a pre-build (failed, declined, second call)
    bool    captureChecked = false;    // this ring's look at the microphone the build would open has landed
    bool    captureAllowed = false;    // ...and it found one it may open while ringing (RingCapture::Allowed)
};

// What Windows says about the capture endpoint the build would open (AudioDeviceLog.h,
// CaptureEndpointInfo).
struct RingCaptureFacts {
    bool found = false;           // the endpoint was given, and it is active
    bool bluetoothBus = false;    // its bus starts with BTH (BTHENUM, BTHHFENUM, BTHLE...)
    bool usbBus = false;          // its bus is USB
    bool containerKnown = false;  // its container id was read
    bool pcContainer = false;     // ...and it is the PC's own, {00000000-0000-0000-FFFF-FFFFFFFFFFFF}
};

enum class RingCapture {
    Allowed,        // built in or on a jack of the PC (the PC's container), or USB
    BluetoothBus,   // the endpoint's own bus is Bluetooth
    OtherDevice,    // through the PC's own adapter but part of another device: Bluetooth audio offload
    Unidentified,   // not given, not active, or its container could not be read
};

// May the microphone be opened while the call only rings (see above)?
inline RingCapture classifyRingCapture(const RingCaptureFacts &f)
{
    if (!f.found) return RingCapture::Unidentified;
    if (f.bluetoothBus) return RingCapture::BluetoothBus;
    if (f.usbBus) return RingCapture::Allowed;
    if (!f.containerKnown) return RingCapture::Unidentified;
    return f.pcContainer ? RingCapture::Allowed : RingCapture::OtherDevice;
}

enum class RingPrebuildStep { Build, Wait, Never };

inline RingPrebuildStep decideRingPrebuild(const RingPrebuildInputs &in)
{
    if (!in.enabled || !in.ringing || in.publisherExists || in.blocked)
        return RingPrebuildStep::Never;
    // Before the waits, so a refused microphone also ends the poll.
    if (in.captureChecked && !in.captureAllowed)
        return RingPrebuildStep::Never;
    if (!in.ringUiShown || in.ringAgeMs < kRingPrebuildSettleMs || !in.warmupDone
        || !in.iceFetchedForRing || !in.captureChecked)
        return RingPrebuildStep::Wait;
    return RingPrebuildStep::Build;
}

// At Answer: carry the pre-built publisher into the call, or drop it and let the
// answer path build one. Dropped when it is not a held ring pre-build, when it failed
// during the ring (its pipeline, its hardware encoder, or a microphone that fell back
// to the silent source: carried, it would send silence while acceptCall's fresh-call
// reset tells every screen the mic is live), or when it is too old (see above).
inline bool keepRingPrebuildAtAnswer(bool heldPrebuild, int64_t ageMs, bool failedDuringRing)
{
    return heldPrebuild && !failedDuringRing && ageMs >= 0 && ageMs <= kRingPrebuildMaxAgeMs;
}

// The held offer and candidates go out on the same gate as the answer path's early
// offer: the user answered, this call's join POST went out (it is sent only after
// the room ack) and our session is still acked in the call's room. Never during the
// ring: an offer then would publish our microphone before the user said yes.
inline bool shouldReleaseHeldOffer(bool holding, bool answering, bool joinPostSent, bool roomAcked)
{
    return holding && answering && joinPostSent && roomAcked;
}

// Another call detected while this one rings. Today the first ring carries on (the
// second gets the "on another call" reply), but its pre-build is dropped, closing the
// microphone; Answer then builds as before. A re-detection of the ringing call
// itself, or a detection with no room, is not a second call.
inline bool secondCallDropsRingPrebuild(bool ringing, bool otherTokenEmpty, bool sameToken)
{
    return ringing && !otherTokenEmpty && !sameToken;
}

} // namespace talq
