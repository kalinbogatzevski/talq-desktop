#pragma once
// Pure, Qt-free chat-sync invariants, extracted so the bug-prone logic is
// unit-testable in isolation (mirrors VersionCompare.h). Callers pass
// primitives; there are no model/network/Qt dependencies here. Each function
// encodes one invariant that, when violated, produced a shipped 0.41.9 bug —
// see docs/superpowers/specs/2026-05-29-chat-sync-hardening-design.md.
#include <algorithm>
#include <climits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace talq {

// H1 — forward-only read marker. Returns true iff posting `lastId` as the
// per-user server read marker would ADVANCE it (never regress it).
// knownServerRead is the freshest per-user read marker the client knows
// (ConversationListModel::lastReadMessageForToken). A device that is behind
// (stale cache / generation-race) or has a topic/thread filter active computes
// a lastId LOWER than the true newest; without this guard markAsRead would
// drag the server marker backward and the next /room refresh would re-inflate
// the server-authoritative unread badge (bugs 2/5/6). MUST gate markAsRead
// only — never markAsUnread, which deliberately posts a lower id.
inline bool shouldPostReadMarker(int lastId, int knownServerRead)
{
    return lastId > 0 && lastId > knownServerRead;
}

// H2 — reconcile index validity. Returns true iff `idx` is a usable index
// into a container of size `size` AND still points at the message id we
// expected (idAtIdx == expectedId). refreshLatest() builds an id->index map
// before its loop, then replaceTempByReferenceId() removes a row mid-loop and
// invalidates every cached index; accessing m_messages[idx] with a stale idx
// is an out-of-bounds read+write (heap corruption / crash in Release) — bug 7.
// Validate with this before every cached-index access.
inline bool reconcileIndexValid(int idx, int size, int idAtIdx, int expectedId)
{
    return idx >= 0 && idx < size && idAtIdx == expectedId;
}

// H5 — newest-first ordering that respects optimistic temps. A pending
// optimistic message carries a NEGATIVE id (a decrementing counter, so a later
// send is MORE negative). It is the NEWEST message and must sort to the FRONT,
// but a plain `a.id > b.id` sinks negatives to the OLDEST slot — that reorders
// (or buries) the user's just-sent message and corrupts the oldest-cursor
// (m_oldestMessageId becomes a negative temp id). Returns true iff message id
// `a` should sort BEFORE `b` in a newest-first list (front = newest = bottom of
// the view). Used by enforceNewestFirstInvariant + the refreshLatest merge so
// both share one ordering authority. Bug: "send two messages, the first one
// disappears/jumps", 2026-06-04.
inline bool messageSortsBefore(int a, int b)
{
    const bool aPending = a < 0, bPending = b < 0;
    if (aPending != bPending) return aPending;  // any pending temp is newer than any real
    if (aPending)             return a < b;     // both temp: more-negative = later send = newer
    return a > b;                               // both real: higher server id = newer
}

// True iff the pair (prevId then curId) is already in newest-first order, i.e.
// curId is NOT newer than prevId. Lets the O(n) ordered-check share the exact
// ordering used by the sort, so the check and the sort can never disagree.
inline bool messagePairOrdered(int prevId, int curId)
{
    return !messageSortsBefore(curId, prevId);
}

// H4 — peer-version freshness. Returns true iff a cached peer-version value
// last observed at lastSeenMs is still within windowMs of nowMs. A
// lastSeenMs of 0 (never stamped) is treated as stale. Outside the window the
// caller should show no version chip rather than a confidently-wrong old
// number (bug 3: home 0.28.3 vs office 0.40.x for the same peer).
inline bool isPeerVersionFresh(long long lastSeenMs, long long nowMs, long long windowMs)
{
    return lastSeenMs > 0 && (nowMs - lastSeenMs) <= windowMs;
}

// H6 — a click on a reaction is a TOGGLE decided by what the user already has, never by a status
// code. Talk 24 answers a repeated POST of the same reaction with 200 "already there" (201 only
// for a new one; ReactionController::react) and has no 409, so a client that waits for a refusal
// before retracting never retracts. `self` is the message's `reactionsSelf`, `emoji` the
// reaction clicked; true means the click should DELETE. Exact byte comparison: "❤" (U+2764)
// and "❤️" (U+2764 U+FE0F) are different reactions to the server and to the pill tint.
inline bool reactionClickRetracts(const std::vector<std::string> &self, const std::string &emoji)
{
    return std::find(self.begin(), self.end(), emoji) != self.end();
}

// H7 — the user's own reaction set after a reaction was added (`present`) or retracted, as a
// set: adding what is already there changes nothing (no duplicate, order kept), retracting
// removes every copy and leaves the rest and their order alone.
inline std::vector<std::string> selfReactionsAfter(std::vector<std::string> self,
                                                   const std::string &emoji, bool present)
{
    if (present) {
        if (std::find(self.begin(), self.end(), emoji) == self.end())
            self.push_back(emoji);
    } else {
        self.erase(std::remove(self.begin(), self.end(), emoji), self.end());
    }
    return self;
}

// H8 — a room's last entry that nobody reads as a message. In a ONE-TO-ONE room Talk makes a
// reaction the room's lastMessage and counts it as 1 unread (verified live: in a group room it does
// neither); the chat view never shows it as a row, so a read marker posted at the newest VISIBLE
// message leaves the room at "1 unread". Not readable: any system row (a reaction is messageType
// "system", systemMessage "reaction"), a deleted comment, and our own message (never unread for us).
// Everything else, an unknown type included, counts as readable, which never skips anything.
inline bool lastEntryIsReadable(const std::string &messageType, const std::string &systemMessage,
                                bool own)
{
    if (own)
        return false;
    if (!systemMessage.empty())
        return false;
    return messageType != "system" && messageType != "comment_deleted";
}

// H8 — the id markAsRead posts (H1's forward-only gate is applied to it afterwards).
//   lastVisibleId       newest server id in the chat view
//   roomLastId          the room list's lastMessage id (0 = unknown)
//   roomLastIsReadable  lastEntryIsReadable() of that entry (true when unknown)
//   topicFiltered       the view is NOT the whole room (a topic is open, or topic messages are hidden)
//   pollSeenUpTo        newest id the open chat's live poll has delivered (0 = not polling this room)
// The marker moves past the visible messages to roomLastId only when every entry in between is one
// the view does not show: the view is the whole room (so nothing was filtered out), the last entry is
// not readable, and the poll has already delivered everything up to it (every delivered row is
// either on screen or a reaction/edit/deletion/call row). A message the room list knows before the
// poll does is therefore never skipped.
inline int readMarkerTarget(int lastVisibleId, int roomLastId, bool roomLastIsReadable,
                            bool topicFiltered, int pollSeenUpTo)
{
    if (lastVisibleId <= 0 || topicFiltered || roomLastId <= lastVisibleId
        || roomLastIsReadable || pollSeenUpTo < roomLastId)
        return lastVisibleId;
    return roomLastId;
}

// H8 — the triggers that bring nothing new to the screen (a poll batch of only reactions/edits/
// system rows, a refresh of the room list) may move the marker only across rows the view does not
// show: never while the server still holds a VISIBLE message unread. That is exactly what "Mark as
// unread" leaves behind (marker below a message on screen), so these triggers cannot undo it.
inline bool hiddenRowsReadAllowed(int lastVisibleId, int knownServerRead)
{
    return lastVisibleId > 0 && knownServerRead >= lastVisibleId;
}

// H9 — Talk keeps ONE read marker per room and none per topic. A view that shows one topic, or
// General without the topics, must not move it past a message the user has not seen in another
// view: that message would stop counting as unread, here and on every other device.
//   id       the message id
//   bucket   its topic id; 0 for General (no topic)
//   counts   lastEntryIsReadable() of it: false for our own, system and deleted rows
//   ownPost  our own message of a kind the server counts as unread (it counts every comment
//            after the marker, ours included)
//   mention  counts, and may mention the user or reply to them
struct ReadEntry {
    int id = 0;
    int bucket = 0;
    bool counts = false;
    bool ownPost = false;
    bool mention = false;
};

// Per bucket, the newest id the user has seen in it on this device. A topic silenced (Never) holds
// the marker like any other since 2026-12-06 (it used to be INT_MAX, which let the marker pass its
// unread and wiped the room's grey number on every device). No entry means nothing seen there yet.
using SeenFloors = std::map<int, int>;

// Topics whose messages are not shown in the room's number on this device: silenced (Never), or
// hidden here. A hidden topic still holds the marker: it is hidden on this device only.
using MutedBuckets = std::set<int>;

inline int seenIn(const SeenFloors &seen, int bucket)
{
    const auto it = seen.find(bucket);
    return it == seen.end() ? 0 : it->second;
}

// The highest id the marker may take. `after` holds the room's messages after `floor`, in
// ascending id order. The cap passes rows that do not count and rows at or below their bucket's
// seen point, and stops just below the oldest message of ANY bucket the user has not seen. It is
// never below `floor` and never past the last entry.
inline int readCap(const std::vector<ReadEntry> &after, int floor, const SeenFloors &seen)
{
    int cap = floor;
    for (const ReadEntry &e : after) {
        if (e.id <= cap)
            continue;
        if (e.counts && e.id > seenIn(seen, e.bucket))
            break;
        cap = e.id;
    }
    return cap;
}

// H9 — is the next page of the room's messages needed before anything is decided? `after` holds the pages
// read so far, `full` says that the last one was full. An unread message of another view holds the marker, and
// with more messages after it than one page has, what was read in the open view behind that page was never looked
// at: its seen point stood still at the page's end, whatever was read and written there (seen 2026-12-20: 118
// unread in one topic, and the answers in General stayed unread). Pages that the marker can pass are
// posted one by one instead. The limit keeps a backlog of weeks from being read at every message.
constexpr int kReadPages = 6;
inline bool readNeedsNextPage(const std::vector<ReadEntry> &after, int floor, const SeenFloors &seen, bool full,
                              int pages)
{
    return full && pages < kReadPages && !after.empty() && readCap(after, floor, seen) < after.back().id;
}

// H10 — the server moves the marker to every message the user posts (files too). After a post
// from here: where to put the marker back, or 0 to leave the server's move alone.
//   after       the room's messages after `before`, ascending
//   before      where the marker was when the post was sent
//   postBucket  the topic the post went to (0 = General; -1 when posts went to several topics,
//               so an unseen message in any of them counts)
// It is put back only when something the user has not seen waits in ANOTHER bucket, and only to
// readCap(), which stops below it. This moves the marker BACK, so H1 must not gate it.
inline int heldMarkerAfterOwnPost(const std::vector<ReadEntry> &after, int before, int postBucket,
                                  const SeenFloors &seen)
{
    if (before <= 0 || after.empty())
        return 0;
    bool other = false;
    for (const ReadEntry &e : after) {
        if (e.counts && e.bucket != postBucket && e.id > seenIn(seen, e.bucket)) {
            other = true;
            break;
        }
    }
    if (!other)
        return 0;
    const int cap = readCap(after, before, seen);
    return cap < after.back().id ? cap : 0;
}

// H9 — how far the open view's seen point may go after a read there. From `seenBefore` it crosses
// the view's own entries (`bucket`) in `after`, oldest first, while each is loaded in the view
// (`loaded(id)`) or does not count, and stops at the first counting one the view has not loaded:
// a page that starts above it (the General view filters the room's newest page on the client) must
// not pass what was never on screen. Entries of other buckets are not looked at.
template <typename Loaded>
inline int seenTopInView(const std::vector<ReadEntry> &after, int bucket, int seenBefore,
                         Loaded loaded)
{
    int top = seenBefore;
    for (const ReadEntry &e : after) {
        if (e.bucket != bucket || e.id <= top)
            continue;
        if (e.counts && !loaded(e.id))
            break;
        top = e.id;
    }
    return top;
}

// What the room's number on this device should say about the messages after `marker` in `after`
// (ascending): the server counts every one of them that is a message, ours and the ones seen here
// included; the number shows only those from others not seen here.
struct UnreadHere {
    int serverCounted = 0;  // what the server counts: messages from others and our own posts
    int unseen = 0;         // from others, not seen here, outside muted buckets
    int muted = 0;          // from others, in a muted bucket and not seen there
    bool mention = false;   // one of the unseen ones may mention the user
};

inline UnreadHere unreadHere(const std::vector<ReadEntry> &after, int marker,
                             const SeenFloors &seen, const MutedBuckets &muted)
{
    UnreadHere r;
    for (const ReadEntry &e : after) {
        if (e.id <= marker)
            continue;
        if (e.counts || e.ownPost)
            ++r.serverCounted;
        if (!e.counts)
            continue;
        const int s = seenIn(seen, e.bucket);
        if (muted.count(e.bucket) > 0) {
            // A silenced topic has no seen point of its own (INT_MAX): all of it is muted.
            if (s == INT_MAX || e.id > s)
                ++r.muted;
            continue;
        }
        if (e.id > s) {
            ++r.unseen;
            if (e.mention)
                r.mention = true;
        }
    }
    return r;
}

} // namespace talq
