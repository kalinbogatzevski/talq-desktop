#pragma once

namespace talq {

// How a call went, seen from this account. The order is stored: add at the end only.
enum class CallKind {
    Placed,      // we started it and somebody came
    Unanswered,  // we started it and nobody came
    Joined,      // a group call somebody else started, and we were in it
    Answered,    // a one-to-one call from the other person, and we were in it
    Missed,      // somebody else's, and we were not in it
    Declined,    // missed because we said no, on this computer
};

} // namespace talq
