#pragma once

#include <climits>
#include <cstdint>
#include <vector>

// TopicOpenPolicy -- where a chat opens when the user clicks it in the chat list and some of its
// unread messages are in topics (#182). Pure: no Qt, no clock. The same rule as TalQ for Android
// (talq.core.repo.topicToOpen).
//
// Talk keeps ONE read marker per conversation and none per topic, and the official clients open a
// conversation on its main chat, where a reply in a topic is easy to miss (nextcloud/spreed#19029).
// Chat apps that keep a read position per topic commonly open a chat at its first unread message.
// TalQ shows topics as tabs, so the nearest equivalent of "start at the oldest unread" is: open the
// tab that holds it.
//
// The rule:
//   - The tab the chat opens on today (General) has something unread, or MAY have (what was read
//     cannot be told from what was loaded): stay. Today's behaviour, and nothing is skipped.
//   - Otherwise open the topic holding the OLDEST unread message, i.e. reading order. A topic the
//     user set to Never (its OWN level, the slashed bell on its chip) never pulls the view: the
//     user said they do not follow it.
//   - Nothing unread anywhere it may go: stay.
// When the pull may run at all (only a click in the chat list, the user has not picked a tab or
// typed meanwhile, the answer came in time) is the caller's part; see MainWindow.

namespace talq::topicopen {

constexpr int kNever = 3;   // Talk's notification level "never"

// How long after the click the topic list may still move the view. Later than this the user is
// reading whatever is on screen, and moving it would take their place away.
constexpr int64_t kPullWindowMs = 5000;

struct Topic {
    int threadId = 0;
    // Where its unread begins: the id of its oldest unread message, or a lower bound when that lies
    // past what was loaded (only used to order the topics). 0 = nothing unread.
    int firstUnreadId = 0;
    int level = 0;          // the topic's own notification level, 0 default .. 3 never
    // firstUnreadId is only a lower bound (the unread lies before what was loaded): it cannot order
    // this topic against another one.
    bool estimated = false;
};

// The topic to open, or 0 to stay on the tab the chat opened on.
// openedTabUnread: that tab has unread messages, or it cannot be told that it has none.
inline int topicToOpen(bool openedTabUnread, const std::vector<Topic> &topics)
{
    if (openedTabUnread)
        return 0;
    int pick = 0;
    int pickFrom = INT_MAX;
    int candidates = 0;
    bool anyEstimated = false;
    for (const Topic &t : topics) {
        if (t.threadId <= 0 || t.firstUnreadId <= 0 || t.level == kNever)
            continue;
        ++candidates;
        anyEstimated = anyEstimated || t.estimated;
        // Oldest first; the lower id on a tie, so the same lists always give the same answer.
        if (t.firstUnreadId < pickFrom || (t.firstUnreadId == pickFrom && t.threadId < pick)) {
            pick = t.threadId;
            pickFrom = t.firstUnreadId;
        }
    }
    // Several topics have unread and the order of at least one is only a guess: which holds the
    // oldest is not known, so stay rather than open one that may not be first. One topic needs no order.
    if (candidates > 1 && anyEstimated)
        return 0;
    return pick;
}

// The answer came soon enough after the click (both readings from one clock).
inline bool inTime(int64_t armedMs, int64_t nowMs)
{
    return nowMs >= armedMs && nowMs - armedMs <= kPullWindowMs;
}

} // namespace talq::topicopen
