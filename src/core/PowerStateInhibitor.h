#pragma once

// Keeps Windows awake and its screen on for the duration of a call, or while a video plays.
//
// TalQ had NO power-state inhibition of any kind, so a screensaver engaging
// mid-call and disrupting it was expected behaviour rather than a glitch
// (field 2026-07-28).
//
// THREAD-SCOPED: SetThreadExecutionState applies to the CALLING THREAD. The
// request must be made and released on ONE thread, or the release silently
// fails to cancel a request registered on another. This class is main-thread
// only — CallManager owns one and drives it from the call state, VideoPlayer another. A thread
// has ONE such state, so they share a count: the last to let go releases it, and a video that
// ends during a call does not let the screen go dark.
//
// The screen stays on in every call, not only with the camera or a share: when
// it turns off, Windows usually locks, in the middle of the call (Kalin,
// 2026-12-17). A lock by the user (Win+L) or by a company policy still works.
namespace talq {

class PowerStateInhibitor
{
public:
    ~PowerStateInhibitor();

    // Idempotent: re-applying the same state is a no-op.
    void update(bool active);

private:
    static void apply(bool active);
    static int s_holders;
    bool m_active = false;
};

} // namespace talq
