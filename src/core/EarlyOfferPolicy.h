#pragma once

// EarlyOfferPolicy -- when a call's publisher may be built and offered BEFORE our
// own call join is confirmed (#130, after TalQ for Android 0.12.1's "early offer"),
// and what a refusal of such an offer means. Pure, no Qt:
// tests/early_offer_policy_test.cpp. CallManager owns the state and the side
// effects (maybeStartPublisherEarly, dropPublisher, the publishOfferRejected slot).
//
// Why the offer may go out before the join (read in upstream
// nextcloud-spreed-signaling master 79a8341, 2026-07-02: server/hub.go
// processMcuMessage, server/clientsession.go GetOrCreatePublisher /
// isSdpAllowedToSendLocked / doLeaveRoom / LeaveCall; and in spreed
// SignalingController::backendRoom, v24.0.4 and master). The signaling build
// deployed for TalQ is a fork that is NOT what was read (it replaces a publisher on
// a new sid, where upstream reuses it: PublisherSidPolicy.h); the offer path is
// assumed to be upstream's, which the live check confirms or not.
//  - the signaling server takes a publisher "offer" from any session in the room
//    that holds publish-audio / publish-video. Talk grants those at the ROOM join,
//    from the participant's permissions; being in the call plays no part. Only
//    "requestoffer" checks the in-call flags (isInSameCall), which is why the
//    requests for other people's streams still wait for the join.
//  - the server closes every publisher of a session that leaves the room or whose
//    in-call flags drop to 0, and a new signaling session starts with none. A
//    publisher built before the join therefore dies with a room re-join (the
//    call-join 404 retry) or a signaling session reset, and is built again then.
//
// Measured before this (2026-10-29 and 2026-11-28): the join POST and the
// signaling server's confirmation of it take 1.2-2.9 s on the server, and only
// then did the publisher build (synchronous, 1-3 s) and its offer start. Building
// while the POST is on its way runs the two side by side.
//
// It waits for this call's own STUN/TURN fetch (a few hundred ms, sent with the
// join POST) rather than build on an earlier call's list: the join-confirmed start
// may fall back on that cache, but an early build would nearly always use it, and
// the fetch is per call so that changed servers or credentials are picked up
// (CallJoinPolicy.h).
//
// Only ANSWERING a call offers early (for now). Placing or joining one with
// startCall keeps the old order: in a one-to-one call the build already runs while
// the other side's phone rings, so nobody waits for it, and a call the server
// refuses to start (403, no permission to start one) would otherwise turn the
// camera on and leave a publisher on the signaling server for nothing.

namespace talq {

struct EarlyPublishInputs {
    bool enabled = true;          // TALQ_NO_EARLY_OFFER is not set (A/B switch)
    bool answering = false;       // Connecting after acceptCall: the user answered (or the TALQ_TEST_EARLY_OFFER_DIAL seam)
    bool joinConfirmed = false;   // REST 200 / HPB lists us in the call: the normal media start builds then
    bool joinPostSent = false;    // this call's join POST went out (it is sent only after the room ack)
    bool roomAcked = false;       // the signaling server still has our session in the call's room
    bool iceFetchedNow = false;   // THIS call's STUN/TURN fetch landed (not a cache from an earlier call)
    bool publisherExists = false; // never a second one
    bool blocked = false;         // this call already lost an early publisher (refused, room re-join, session reset)
};

inline bool shouldStartPublisherEarly(const EarlyPublishInputs &in)
{
    return in.enabled && in.answering && !in.joinConfirmed && in.joinPostSent
        && in.roomAcked && in.iceFetchedNow && !in.publisherExists && !in.blocked;
}

// "Not allowed to publish." names no offer and no sid. It is read as the refusal of
// an early offer only while one is outstanding: sent before the join was
// confirmed and not answered yet (an answer means the server took it). Anything
// else (a later offer, a screen share) is only logged, as before #130.
enum class EarlyRefusalAction {
    NotEarly,       // not about an early offer: log only
    RebuildAtJoin,  // drop it; the join-confirmed media start builds a new one
    RebuildNow,     // the join was confirmed meanwhile: drop it and build a new one now
};

inline EarlyRefusalAction decideEarlyOfferRefusal(bool earlyOfferOutstanding, bool joinConfirmed)
{
    if (!earlyOfferOutstanding) return EarlyRefusalAction::NotEarly;
    return joinConfirmed ? EarlyRefusalAction::RebuildNow : EarlyRefusalAction::RebuildAtJoin;
}

} // namespace talq
