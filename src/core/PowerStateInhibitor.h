#pragma once

// Keeps Windows awake and its screen on for the duration of a call.
//
// TalQ had NO power-state inhibition of any kind, so a screensaver engaging
// mid-call and disrupting it was expected behaviour rather than a glitch
// (field 2026-07-28).
//
// THREAD-SCOPED: SetThreadExecutionState applies to the CALLING THREAD. The
// request must be made and released on ONE thread, or the release silently
// fails to cancel a request registered on another. This class is main-thread
// only — CallManager owns it and drives it from the call state.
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
    void update(bool inCall);

private:
    void apply(bool inCall);
    bool m_inCall = false;
};

} // namespace talq
