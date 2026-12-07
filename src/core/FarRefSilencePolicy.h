#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// FarRefSilencePolicy -- pure decision for "the AEC far-end reference is ARRIVING but
// carries digital silence while received audio is being played". No Qt, no GStreamer,
// no clock: the caller feeds it millisecond readings from ONE monotonic clock, so it is
// unit-testable without a call -- see tests/far_ref_silence_policy_test.cpp.
//
// Why it exists. The reference is a WASAPI loopback of one render endpoint. When the
// sound moves to another endpoint mid-call (the user or Windows switches the output),
// the loopback can keep delivering level messages from an endpoint nothing plays to:
// FarRefStallPolicy.h (which judges message ARRIVAL) sees a healthy reference, the
// level reads the loopback's digital-silence floor, and the canceller has nothing to
// subtract while the other party hears their own voice. This detects that one case,
// for the log; it changes nothing in the audio path.
//
// What counts:
//   - "silent" = a reference level message at or below silentDb (-90 dB). Any message
//     above it ends the episode, so a working reference, which follows every word the
//     far end says, never accumulates anything.
//   - "received audio flowing" = a played peer's peak above rxAudibleDb (-60 dB, the
//     floor the "RX audio peak" line calls SILENT) within the last rxBridgeMs. The
//     bridge covers the gaps between words; a longer pause stops the count without
//     resetting it. A peer whose playback is muted must not be fed: its meter still
//     moves while nothing reaches the speaker.
//   - the warning fires once blindMs (20 s) of flowing received audio has passed with
//     the reference silent throughout, then at most once per repeatMs while it lasts.
//   - a reference that is NOT arriving (refAlive false) is the stall watchdog's case:
//     nothing is counted then. The caller resets the episode on every re-open.
//
// What this does NOT cover: a reference that is genuinely silent because the far end
// is muted at the OS level while our meter (before the sink) still moves, or a playback
// path that bypasses the endpoint the loopback captures. Both read the same from here.

namespace talq {

struct FarRefSilenceConfig {
    double silentDb    = -90.0;   // reference level at or below this = digital silence
    double rxAudibleDb = -60.0;   // played peer peak above this = received audio
    int    rxBridgeMs  = 1500;    // received audio counts as flowing this long after its last audible message
    int    blindMs     = 20000;   // flowing received-audio time with a silent reference before the warning
    int    repeatMs    = 60000;   // at most one warning per this long within one episode
    int    maxStepMs   = 2000;    // one tick never adds more than this (a stalled main thread is not flow)
};

enum class FarRefSilenceEvent { None, Blind };

class FarRefSilencePolicy {
public:
    FarRefSilencePolicy() = default;
    explicit FarRefSilencePolicy(FarRefSilenceConfig cfg) : m_c(cfg) {}

    // A new reference (watchdog armed, source re-opened or re-aimed): forget the episode.
    void reset()
    {
        m_silentSinceMs = -1;
        m_flowMs = 0;
        m_lastTickMs = -1;
        m_lastRxMs = -1;
        m_rxPeakDb = -200.0;
        m_warned = false;
        m_lastWarnMs = -1;
    }

    // A reference level message ARRIVED with this level. Returns true exactly once when a
    // reference that was reported blind carries sound again (the caller logs the end).
    bool onFarRef(int64_t nowMs, double db)
    {
        if (db > m_c.silentDb) {
            const bool wasWarned = m_warned;
            m_silentSinceMs = -1;
            m_flowMs = 0;
            m_rxPeakDb = -200.0;
            m_warned = false;
            m_lastWarnMs = -1;
            return wasWarned;
        }
        if (m_silentSinceMs < 0) {
            m_silentSinceMs = nowMs;
            m_rxPeakDb = -200.0;
        }
        return false;
    }

    // A played peer's peak level (dBFS) was metered.
    void onRxPeak(int64_t nowMs, double db)
    {
        if (db <= m_c.rxAudibleDb) return;
        m_lastRxMs = nowMs;
        if (m_silentSinceMs >= 0 && db > m_rxPeakDb) m_rxPeakDb = db;
    }

    // Once per watchdog tick. refAlive: a reference message arrived recently.
    FarRefSilenceEvent onTick(int64_t nowMs, bool refAlive)
    {
        const int64_t step = (m_lastTickMs >= 0 && nowMs > m_lastTickMs)
                                 ? std::min<int64_t>(nowMs - m_lastTickMs, m_c.maxStepMs) : 0;
        m_lastTickMs = nowMs;
        if (!refAlive || m_silentSinceMs < 0) return FarRefSilenceEvent::None;
        const bool flowing = m_lastRxMs >= 0 && nowMs >= m_lastRxMs && nowMs - m_lastRxMs <= m_c.rxBridgeMs;
        if (flowing) m_flowMs += step;
        if (m_flowMs < m_c.blindMs) return FarRefSilenceEvent::None;
        if (m_warned && nowMs - m_lastWarnMs < m_c.repeatMs) return FarRefSilenceEvent::None;
        m_warned = true;
        m_lastWarnMs = nowMs;
        return FarRefSilenceEvent::Blind;
    }

    // How long the reference has been silent (ms), or -1 when it is not.
    int64_t silentForMs(int64_t nowMs) const
    {
        return m_silentSinceMs < 0 ? -1 : (nowMs > m_silentSinceMs ? nowMs - m_silentSinceMs : 0);
    }
    int64_t flowMs() const { return m_flowMs; }       // received-audio time counted in this episode
    double rxPeakDb() const { return m_rxPeakDb; }    // loudest played peak in this episode; -200 = none
    bool warned() const { return m_warned; }
    const FarRefSilenceConfig &config() const { return m_c; }

private:
    FarRefSilenceConfig m_c{};
    int64_t m_silentSinceMs = -1;
    int64_t m_flowMs = 0;
    int64_t m_lastTickMs = -1;
    int64_t m_lastRxMs = -1;
    double  m_rxPeakDb = -200.0;
    bool    m_warned = false;
    int64_t m_lastWarnMs = -1;
};

// The inverse of the peer VU meter's mapping (SubscribeWebrtcSrc's bus watch: peak dB in
// -100..0 -> ((dB + 100) / 100)^2 in 0..1), so a caller that only has the meter value can
// feed onRxPeak. Exact inside the meter's range; values outside it were clamped there.
inline double peakDbFromMeterLevel(double level)
{
    const double l = std::clamp(level, 0.0, 1.0);
    return std::sqrt(l) * 100.0 - 100.0;
}

}  // namespace talq
