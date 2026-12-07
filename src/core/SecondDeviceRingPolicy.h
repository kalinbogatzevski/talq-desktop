#pragma once

// SecondDeviceRingPolicy -- pure decisions for a user signed in on several
// devices: do not ring (or stop ringing) for a call our own user is already in
// on another device, and never revert the account-wide "In a call" status from
// a device that did not join the call. No Qt -- see
// tests/second_device_ring_policy_test.cpp. CallManager gathers the evidence
// (HPB session maps, GET call/{token}) and owns the ring/teardown side effects.
//
// 2026-09-16 RCA, defect D12 (a user's second device, not the one in the call):
//  - two calls detected by the conversation poll rang for 60 s although the
//    user was in both on another device. The poll's self-ring guard reads
//    `participantInCallFlags`, a field Talk 24.0.4 does not send
//    (RoomFormatter.php sends `participantFlags`, and only for the REQUESTING
//    session), so it never fired. This device's signaling was in another room,
//    so only REST can tell.
//  - a third call rang; the user's own other session JOINED 8 s later (HPB
//    update, this device still Incoming) and the ring ran on for another 53 s.
//    Own-user joins were only ignored while Idle.
//  - Every ring timeout ends in teardown -> leaveCallOnServer(wasJoined=false),
//    which acks immediately -> callServerLeaveAcked -> revertStuckCall(). Talk
//    sets messageId "call" when an attendee's session enters a call (spreed
//    lib/Status/Listener.php), so the ringing device reverted the status of the
//    device that WAS in the call.

namespace talq {

// Before ringing, wait at most this long for GET call/{token}. That GET is a
// plain SELECT (no backend notification) and normally answers in one RTT; the
// cap keeps a hung request (RCA A3) from delaying a real call. A reply that
// lands after the cap can still stop the ring.
constexpr int kRingPrecheckMaxWaitMs = 2500;
// While ringing, re-check for our own user joining elsewhere this often (the
// only signal when our signaling is in a different room). Every ringing device
// that is not viewing the call's room sends these, so a group call fans them
// out across the room's members; 10 s keeps a ring answered elsewhere short
// (5 s on average) at half the requests of 5 s. A tick is skipped while the
// previous GET is still outstanding (CallManager::checkRingAnsweredElsewhere).
constexpr int kRingingSelfCheckIntervalMs = 10000;

enum class OwnPresence {
    Unknown,           // no usable evidence
    NotInCall,         // the server's call list has no other session of ours
    InCallElsewhere,   // another session of our user is in this call
};

// One row of GET call/{token} (spreed CallController::getPeersForCall:
// actorType, actorId, sessionId, lastPing), pre-classified by the caller.
struct CallPeerRow {
    bool actorIsUser = false;     // actorType == "users"
    bool actorIsSelfUser = false; // actorId == our Nextcloud user id
    bool isThisDevice = false;    // the row's Nextcloud session maps to our own HPB session
};

template <class Rows>
OwnPresence ownPresenceFromCallPeers(bool restOk, bool selfUserKnown, const Rows &rows)
{
    if (!restOk || !selfUserKnown) return OwnPresence::Unknown;
    for (const CallPeerRow &r : rows)
        if (r.actorIsUser && r.actorIsSelfUser && !r.isThisDevice)
            return OwnPresence::InCallElsewhere;
    return OwnPresence::NotInCall;
}

// HPB evidence: in the room our signaling is joined to, how many sessions of
// our user other than our own carry an in-call flag. Only positive evidence
// counts -- a participants update is applied entry by entry, so a peer's JOINED
// can be handled before our sibling's entry in the same update.
inline OwnPresence ownPresenceFromHpb(bool roomMatches, bool selfUserKnown, int otherOwnSessionsInCall)
{
    if (!roomMatches || !selfUserKnown) return OwnPresence::Unknown;
    return otherOwnSessionsInCall > 0 ? OwnPresence::InCallElsewhere : OwnPresence::Unknown;
}

enum class IncomingRingAction { Ring, SuppressInCallElsewhere };

// Unknown rings: a spurious ring beats a missed call.
inline IncomingRingAction decideIncomingRing(OwnPresence p)
{
    return p == OwnPresence::InCallElsewhere ? IncomingRingAction::SuppressInCallElsewhere
                                             : IncomingRingAction::Ring;
}

inline bool shouldStopRinging(OwnPresence p) { return p == OwnPresence::InCallElsewhere; }

// An HPB JOINED edge while ringing: is it our own user on another session?
inline bool isOwnOtherSession(bool selfUserKnown, bool sameUser, bool sameSession)
{
    return selfUserKnown && sameUser && !sameSession;
}

// Where a ring's own-user evidence comes from. When our signaling is joined
// (acked) to the call's room, the HPB own-session JOINED edge already stops a
// ring answered elsewhere, so REST is neither waited on (HPB-detected rings)
// nor polled while ringing (review CR-9: every ring waited up to 2.5 s and
// every ringing device sent ~12 GETs). What the HPB maps cannot show is a
// sibling that was already in the call before our signaling entered the room
// (joining a room delivers no in-call list, spreed-signaling room.go
// AddSession), hence one non-blocking GET once an HPB-detected ring starts.
// (The account-status revert rule for a device that never joined lives in
// talq::planCallEnd, core/CallJoinPolicy.h.)
struct RingEvidencePlan {
    bool waitForRest = false;          // hold the ring for GET call/{token}, capped
    bool deferOneTurn = false;         // re-check the HPB maps after the current update is applied
    bool restCheckAtRingStart = false; // one GET after ringing starts; a hit stops the ring
    bool pollRestWhileRinging = false; // GET every kRingingSelfCheckIntervalMs
};

inline RingEvidencePlan planRingEvidence(bool fromHpbEvent, bool signalingInCallRoomAcked)
{
    RingEvidencePlan p;
    if (fromHpbEvent && signalingInCallRoomAcked) {
        p.deferOneTurn = true;
        p.restCheckAtRingStart = true;
        return p;
    }
    p.waitForRest = true;
    p.pollRestWhileRinging = !signalingInCallRoomAcked;
    return p;
}

// An incoming call detected while an earlier detection's evidence is still
// being gathered. The earlier one keeps its check and rings first; a different
// call is the second call and takes the busy path (notification + 1:1
// auto-reply), exactly as when the first had already started ringing. Letting
// it replace the pending check silently dropped the first call: no ring, no
// busy reply (the conversation poll reports each call start only once).
enum class RingDetection {
    StartCheck,       // nothing pending: gather evidence for this call
    AlreadyChecking,  // the same call again (poll and HPB both saw it)
    SecondCall,       // another call's check is pending: reply busy
};

inline RingDetection classifyRingDetection(bool checkPending, bool sameCall)
{
    if (!checkPending) return RingDetection::StartCheck;
    return sameCall ? RingDetection::AlreadyChecking : RingDetection::SecondCall;
}

// #183 "add to call", seen from the person being added. We ring someone (our own
// one-to-one call, Outgoing: nobody answered yet) who is busy in another call, and
// they add us to it: Talk never puts a third person into a one-to-one, so their TalQ
// moves the call into a new group conversation (or rings us into their group call),
// and Talk rings us there. While our ring-out runs, that ring is a second call: a busy
// toast, never a ring, and they wait for us until our 60 s ring-out ends.
//
// Their TalQ offers "add to call" only from the toast it raises when our ring reaches
// it during their call, and in a one-to-one that same moment sends us the "talq/busy"
// chat reply (CallManager::maybeReplyBusy; onPeerBusy here). So a ring from another
// room is looked at ONLY when the person we ring told us they were busy: without that
// reply it stays a second call, as before, and our own call is never ended because
// someone we ring happens to be in a meeting we were invited to (release review,
// 2026-12-07). The reply goes out at most once a minute per room, so a redial inside
// that minute gets none, and a ring-out lasts at most 60 s: a reply up to
// kCalleeBusyReplyWindowMs old still counts (two minutes, plus the poll's delay).
// The window reads the reply only from the chat it shows (main.cpp, newMessagesAtEnd
// -> onPeerBusy), so it is not seen while another chat is open, and the ring can be read
// before it (code review, 2026-12-07). The conversation poll reports a call start once,
// so such a ring does not wait for the reply: it reads the room we ring out in once
// (CallManager::readCalleeBusyReply; the newest messages, never marking them read) and
// then decides as if the reply had been seen. A reply that reaches the server only after
// that read (second review, 2026-12-07) is caught only while the ring is held
// (kHeldCalleeRingMs) and only when the window shows it (onPeerBusy): with another chat
// open such a late reply is still missed. It is sent before their user can click "add",
// several round trips before Talk rings us, so it is normally there long before.
constexpr long long kCalleeBusyReplyWindowMs = 150000;

inline bool calleeToldUsBusy(bool replyInThisRoom, long long replyAgeMs)
{
    return replyInThisRoom && replyAgeMs >= 0 && replyAgeMs <= kCalleeBusyReplyWindowMs;
}

// A ring from another room while we ring out and no busy reply was seen here: read the
// room we ring out in for it first. Only from a one-to-one ring-out (the reply is never
// sent into a group), and only where the check below would follow.
inline bool ringDuringRingOutReadsBusyReply(bool ringingOut, bool ringOutIsOneToOne, bool calleeSaidBusy,
                                            bool noOtherRoom, bool otherRoomIsOneToOne)
{
    return ringingOut && ringOutIsOneToOne && !calleeSaidBusy && !noOtherRoom && !otherRoomIsOneToOne;
}

// The age of a reply read from the room: the server's timestamp against our clock. A
// clock a little behind the server's makes a fresh reply look sent "in the future"; up
// to kCalleeBusyClockSlackMs of that counts as just sent, more as unknown (-1, so the
// reply does not count: the old behaviour). A clock far off the server's can misjudge
// the age either way; the GET below (the person we ring is in that call) still stands.
constexpr long long kCalleeBusyClockSlackMs = 30000;

inline long long calleeBusyReplyAgeMs(long long nowMs, long long sentMs)
{
    const long long age = nowMs - sentMs;
    if (age >= 0) return age;
    return age >= -kCalleeBusyClockSlackMs ? 0 : -1;
}

// That read holds back the busy notice of EVERY group call that rings while we ring
// someone in a one-to-one, most of them nothing to do with "add to call", and a stalled
// request would hold it until the 30 s inactivity timeout (second review, 2026-12-07).
// So the notice waits at most this long; an answer that comes later can still let that
// call ring while it is held (below).
constexpr int kBusyReplyReadMaxWaitMs = 3000;

// A ring the read left a second call is held this long from when it rang: if the busy
// reply then reaches us (stored on the server after the read, or the poll of the open
// chat brought it later), that call still gets the check below (CallManager::
// recheckHeldCalleeRing). Then it is dropped without a word: its busy notice stands.
// Only while we still ring out in the same call; a re-detection of the same call does
// not restart the clock. One ring is held at a time: when two group calls ring within
// the same few seconds of one ring-out, only the later one is held (a known limit; it
// also needs a read that stalls).
constexpr long long kHeldCalleeRingMs = 10000;

inline bool heldCalleeRingCounts(bool sameRingOut, long long heldForMs)
{
    return sameRingOut && heldForMs >= 0 && heldForMs <= kHeldCalleeRingMs;
}

// Then a ring from another room first asks GET call/{token} whether the person we
// ring is in that call. Only a group room can hold that call (a one-to-one with
// someone else never has the person we ring in it); a room the list does not know
// yet counts as a group.
inline bool ringDuringRingOutNeedsCheck(bool ringingOut, bool calleeSaidBusy, bool noOtherRoom,
                                        bool otherRoomIsOneToOne)
{
    return ringingOut && calleeSaidBusy && !noOtherRoom && !otherRoomIsOneToOne;
}

// The answer: our ring-out gives way (we hang it up, then that call rings as any
// call does) only when the GET answered, we still ring out in the same call, and the
// person we ring is in that call. Anything else keeps the busy path: a wrong "yes"
// ends a call we are placing. Never under Do Not Disturb: the new call would then be
// refused, and we would be left with neither call.
inline bool ringOutGivesWay(bool restOk, bool sameRingOut, bool calleeInThatCall, bool doNotDisturb)
{
    return restOk && sameRingOut && calleeInThatCall && !doNotDisturb;
}

// When a ring starts, which in-call sessions of the call's room (HPB maps) go
// into the call's participant list. The evidence gathering can hold the ring
// for an event-loop turn or a REST round trip, so the JOINED edges of the
// caller and of anyone else already in the call were handled while this device
// was still Idle and registered nobody. Without this the caller's tile had no
// name and camera-off/muted defaults, and a second in-call peer was never
// subscribed after Accept. Our own session and our own user's other sessions
// are not participants of the call ringing here.
inline bool seedsRingParticipant(bool isOwnSession, bool isOwnUserSession, int hpbCallFlags)
{
    constexpr int kInCall = 1;
    return !isOwnSession && !isOwnUserSession && (hpbCallFlags & kInCall) != 0;
}

} // namespace talq
