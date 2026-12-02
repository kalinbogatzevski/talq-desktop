#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

// AecLeadPolicy -- pure decisions for the "AEC align" controller: given the measured
// echo delay, how far to move the loopback reference's timestamps so the reference
// reaches the echo canceller BEFORE its echo, and when to give a shift back. No
// toolkit, no media framework, no clock, no threads: the caller feeds plain numbers
// (milliseconds from one monotonic clock), so the whole policy is unit-testable
// without a call -- see tests/aec_lead_policy_test.cpp. The delay estimator that
// produces D_raw lives in AecDelayEstimator.h; this header never sees it.
//
// Why it exists (field bench 2026-10-30): the canceller needs the reference ahead of
// its echo, and the reference's timestamps depend on machine state. On one laptop the
// reference ran about 285 ms late (D_total -245 ms): no cancellation, residual -23 dB.
// A forced 280 ms shift of the reference timestamps restored full cancellation (-68 dB,
// D_total +39 ms), while shifts of 330 ms and more failed: the data is only so early
// (the "headroom"), no label can fix a reference that physically arrives late.
//
// THE QUANTITIES (all milliseconds)
//   D_raw : mic echo running time minus the reference sample's running time, measured
//           on the RAW reference labels, i.e. BEFORE any shift this controller applied.
//           That is what makes the policy OPEN LOOP: D_raw does not move when S moves,
//           so feeding the same D_raw after a change must give "hold" (a closed loop on
//           the shifted labels oscillated in simulation).
//   S     : the shift, reference labels moved EARLIER by S (S > 0 helps a late reference).
//   L     : latency of the probe path; delay: the plugin's own buffering. Both measured.
//   lead  = D_raw + S - L + delay     (bench window, Phase D 2026-10-30: the canceller works for
//                                      lead +4 .. +44 and fails at <= -10 and at >= +58; the
//                                      target is the middle of it, 25)
//   S*    = target + L - delay - D_raw (the S that puts the lead on the target)
//   m     : headroom, the largest EXTRA shift that is physically still available.
//           Raising S by dS lowers m by dS (HeadroomMin keeps its 1 s and 10 s minima).
//
// THE RULES
//   - Act only on a LOCKED estimate, in mode On (Observe reports the same decision and
//     the caller logs "would shift"), with L known and no forced shift in effect.
//   - Trigger: lead < lowEdge (reference too late: raise S) or lead > leadHigh (reference too
//     EARLY, a slow render path such as Bluetooth or HDMI: delay the labels, S < 0). Between
//     the two the lead is fine: hold. Both edges sit inside the measured window with room to
//     spare, and the target is its middle, so one shift lands well away from either edge.
//     Negative shifts are on by default; TALQ_AEC_ALIGN_ALLOW_NEG=0 makes the upper edge a
//     log line (`lead-high`) again, and stops the drift rule at S = 0 too. A delay needs no
//     headroom: the data is already there.
//   - A raise never exceeds the headroom: S <= S_cur + min(m10s, m1s) - margin. A capped
//     result is accepted only if it still leaves lead >= 5 ms; otherwise the machine is
//     "unfixable by labels" and we hold (`no-headroom`) rather than shift for nothing.
//   - Minimum step and dwell stop hunting. A back-off (the guard, below) bypasses dwell.
//   - THE GUARD: if the last second's minimum headroom stays negative while S > 0, the
//     shift is eating data that is not there. "Stays" = backoffTicks consecutive ticks
//     (a one-off reference stall dips m1s for at most 1.2 s, i.e. 3 ticks, and is not a
//     shortage). Back off by (margin - the least negative m1s of the streak) at once and
//     latch the result as a ceiling, so the policy cannot re-raise into the same wall
//     (raise / back-off ping-pong). The ceiling belongs to ONE timeline and ONE lock: it is
//     released on a reset, on a re-lock to a different delay, and after capLatchTtlS.
//   - S never moves AGAINST the sign of S* - S. The clamps (minNegShiftMs, maxShiftMs) bound what this
//     controller chooses, they are not a place to pull S back to: the drift rule's lower bound is
//     wider (-driftMaxShiftMs; its raises stop at maxShiftMs, as the controller's do), so S can stand
//     below the clamp when a lock arrives late, and clamping S* to -150 from S = -200 would turn "the
//     reference is too early" into a raise.
//   - THE DRIFT RULE (DriftKeeper / decideDrift, at the end of this file) needs no lock: it holds
//     the margin the timeline started with against two clocks that drift apart, and stands down
//     once the estimator locks (decideShift owns S then; D_raw carries the drift) -- except while
//     the controller is pinned at its lower clamp (alignControllerPinnedLow), where it cannot follow
//     a reference that keeps falling behind: there the rule goes on LOWERING S beside the lock, but
//     not past the lead's lower edge when the lock's lead is known.

namespace talq {

enum class AlignMode { Off, Observe, On };

// The ONE place the shipped default lives. On since 0.79.2 (bench on the second test laptop, Phase E: the canceller
// works with it and fails without it; the first test laptop, which has no echo path, never shifts). Known limit:
// a far end that echoes a headset user back looks like a late reference (see the plan doc);
// TALQ_AEC_ALIGN=off|observe switches it back.
constexpr AlignMode kAlignDefaultMode = AlignMode::On;

// "No change yet this build" for AlignInput::sinceChangeMs / BackoffInput::sinceBackoffMs.
constexpr double kAlignNeverMs = 1e12;

inline const char *alignModeName(AlignMode m)
{
    switch (m) {
    case AlignMode::Off:     return "off";
    case AlignMode::Observe: return "observe";
    case AlignMode::On:      return "on";
    }
    return "off";
}

// Every switch and constant of the controller. Defaults are the shipped values.
struct AlignParams {
    // TALQ_AEC_ALIGN*  (environment switches, see fromGetter)
    AlignMode mode        = kAlignDefaultMode;   // TALQ_AEC_ALIGN = off | observe | on
    double targetMs       = 25.0;    // _TARGET_MS    lead the shift aims for (middle of the +4 .. +44 window)
    double lowEdgeMs      = 8.0;     // _LOW_MS       a lead below this triggers action
    double leadHighMs     = 45.0;    // _HIGH_MS      a lead above this triggers a delay (needs allowNeg)
    double marginMs       = 20.0;    // _MARGIN_MS    headroom always left unused
    double minStepMs      = 15.0;    // _MIN_STEP_MS  smaller changes are not worth the glitch
    double dwellS         = 20.0;    // _DWELL_S      minimum time between changes
    double maxShiftMs     = 500.0;   // _MAX_SHIFT_MS upper clamp of S (the drift rule's raises too)
    bool   allowNeg       = true;    // _ALLOW_NEG    negative shifts (=0 turns the upper edge into a log line)
    bool   driftOn        = true;    // _DRIFT        the drift rule moves S (=0: it only logs "WOULD DRIFT-SHIFT")
    // TALQ_TEST_REF_LABEL_SKEW_MS=<n>[,AT_MS=<t>]  test only: skew added to the SOURCE label
    double labelSkewMs    = 0.0;
    double labelSkewAtMs  = 0.0;     // when the skew starts, from the first buffer

    // Constants without a switch.
    double minNegShiftMs  = -150.0;  // lower clamp of S when allowNeg
    double cappedLeadMinMs = 5.0;    // a capped raise must still leave at least this lead
    double backoffTriggerMs = -5.0;  // guard: m1s below this means the shift outruns the data
    int    backoffTicks   = 4;       // ... on this many consecutive 500 ms ticks (a stall shows in <= 3)
    double backoffGapMs   = 2000.0;  // guard acts at most once per this (> the 1 s window)
    double capLatchTtlS   = 120.0;   // a back-off ceiling lapses after this
    double delayFallbackMs = 0.0;    // plugin delay when it could not be measured: it keeps 0 then too
    double delayMaxMs     = 100.0;   // plugin delay clamp
    // The drift rule (decideDrift). The margin it reads moves in 10 ms quanta (the reference
    // arrives in 10 ms buffers), so the trigger is two quanta, not one: one quantum is flicker.
    double driftTriggerMs  = 15.0;   // a margin change this large, in three 10 s buckets in a row, is corrected
    double driftMaxPpm     = 1000.0; // rate cap: a correction never outruns 1 ms per s since the last action
    double driftStepMs     = 30.0;   // a bucket-to-bucket change this large is a STEP (no clock is that fast)
    double driftDwellS     = 20.0;   // minimum time between two actions of the rule
    double driftMaxShiftMs = 500.0;  // |S| bound of the rule: minNegShiftMs (-150) is used up in ~17 min at
                                     // 150 ppm, and the loopback's 500 ms ring re-syncs by 500 anyway
                                     // (its raises stop at maxShiftMs too, decideDrift)
    double driftFloorMs    = 5.0;    // the newest bucket's margin at or below this (the canceller fails at -10) ...
    double driftQuantumMs  = 10.0;   // ... and a quantum under the baseline: one quantum is corrected, on ONE bucket
    double warnMarginMs    = -10.0;  // m10s below this with no positive shift in effect ...
    double warnHoldMs      = 11000.0;// ... for longer than the 10 s window: warn once per timeline

    // Reads the switches through `get(name) -> const char *` (nullptr when unset), so the
    // parsing is testable; fromEnvironment() hands it getenv. Garbage keeps the default,
    // numbers are clamped to a sane range.
    template <class Get>
    static AlignParams fromGetter(Get get)
    {
        AlignParams p;
        p.mode = parseMode(get("TALQ_AEC_ALIGN"), p.mode);
        p.targetMs   = parseMs(get("TALQ_AEC_ALIGN_TARGET_MS"),   p.targetMs,   10.0, 200.0);
        p.lowEdgeMs  = parseMs(get("TALQ_AEC_ALIGN_LOW_MS"),      p.lowEdgeMs,   0.0,  100.0);
        p.leadHighMs = parseMs(get("TALQ_AEC_ALIGN_HIGH_MS"),     p.leadHighMs,  10.0, 400.0);
        p.marginMs   = parseMs(get("TALQ_AEC_ALIGN_MARGIN_MS"),   p.marginMs,    0.0,  200.0);
        p.minStepMs  = parseMs(get("TALQ_AEC_ALIGN_MIN_STEP_MS"), p.minStepMs,   1.0,  200.0);
        p.dwellS     = parseMs(get("TALQ_AEC_ALIGN_DWELL_S"),     p.dwellS,      0.0,  600.0);
        p.maxShiftMs = parseMs(get("TALQ_AEC_ALIGN_MAX_SHIFT_MS"), p.maxShiftMs, 0.0,  500.0);
        p.allowNeg = parseBool(get("TALQ_AEC_ALIGN_ALLOW_NEG"), p.allowNeg);
        p.driftOn  = parseBool(get("TALQ_AEC_ALIGN_DRIFT"), p.driftOn);
        if (p.lowEdgeMs >= p.targetMs) p.lowEdgeMs = p.targetMs - 1.0;   // the trigger must sit below the target
        if (p.leadHighMs <= p.targetMs) p.leadHighMs = p.targetMs + 1.0; // ... and the upper one above it
        if (const char *skew = get("TALQ_TEST_REF_LABEL_SKEW_MS")) {
            char *end = nullptr;
            const double v = std::strtod(skew, &end);
            if (end != skew && std::isfinite(v)) p.labelSkewMs = std::min(1000.0, std::max(-1000.0, v));
            for (const char *at = skew; *at; ++at) {
                if (at[0] == 'A' && at[1] == 'T' && at[2] == '_' && at[3] == 'M' && at[4] == 'S' && at[5] == '=') {
                    const double t = std::strtod(at + 6, &end);
                    if (end != at + 6 && std::isfinite(t)) p.labelSkewAtMs = std::min(3.6e6, std::max(0.0, t));
                    break;
                }
            }
        }
        return p;
    }
    static AlignParams fromEnvironment()
    {
        return fromGetter([](const char *name) { return std::getenv(name); });
    }

    static AlignMode parseMode(const char *s, AlignMode def)
    {
        if (!s) return def;
        char b[16] = {};
        size_t n = 0;
        for (; s[n] && n + 1 < sizeof b; ++n) b[n] = static_cast<char>(s[n] >= 'A' && s[n] <= 'Z' ? s[n] + 32 : s[n]);
        if (s[n]) return def;                                   // too long to be a mode
        auto is = [&b](const char *w) { return sameWord(b, w); };
        if (is("off") || is("0") || is("false") || is("no"))     return AlignMode::Off;
        if (is("observe"))                                       return AlignMode::Observe;
        if (is("on") || is("1") || is("true") || is("yes"))      return AlignMode::On;
        return def;
    }

private:
    // 1/t/y(es)/on = true, 0/f/n(o)/off = false (first letter, any case); anything else keeps the default.
    static bool parseBool(const char *s, bool def)
    {
        if (!s) return def;
        switch (s[0]) {
        case '1': case 't': case 'T': case 'y': case 'Y': return true;
        case '0': case 'f': case 'F': case 'n': case 'N': return false;
        case 'o': case 'O': return s[1] == 'n' || s[1] == 'N' ? true : (s[1] == 'f' || s[1] == 'F' ? false : def);
        default: return def;
        }
    }
    static bool sameWord(const char *a, const char *b)
    {
        for (; *a && *a == *b; ++a, ++b) {}
        return *a == *b;
    }
    static double parseMs(const char *s, double def, double lo, double hi)
    {
        if (!s) return def;
        char *end = nullptr;
        const double v = std::strtod(s, &end);
        if (end == s || !std::isfinite(v)) return def;
        return std::min(hi, std::max(lo, v));
    }
};

// ---------------------------------------------------------------------------------
// decideShift

enum class AlignHold {
    None,          // not a hold: the decision is a Set
    Off,           // mode off
    NotLocked,     // no locked estimate (or a non-finite reading)
    LUnknown,      // probe latency not known yet: the lead cannot be computed
    Forced,        // a forced shift is in effect: the controller observes only
    InBand,        // lead between lowEdge and leadHigh: nothing to fix
    LeadHigh,      // lead above leadHigh and negative shifts are switched off: log only
    NegDisabled,   // the fix would need a negative shift and they are off
    NoHeadroom,    // the data is not there (or the cap leaves too little lead): unfixable by labels
    MinStep,       // the change is smaller than the minimum step
    Dwell,         // too soon after the previous change
};

inline const char *alignHoldName(AlignHold h)
{
    switch (h) {
    case AlignHold::None:        return "none";
    case AlignHold::Off:         return "off";
    case AlignHold::NotLocked:   return "not-locked";
    case AlignHold::LUnknown:    return "L-unknown";
    case AlignHold::Forced:      return "forced";
    case AlignHold::InBand:      return "in-band";
    case AlignHold::LeadHigh:    return "lead-high";
    case AlignHold::NegDisabled: return "neg-disabled";
    case AlignHold::NoHeadroom:  return "no-headroom";
    case AlignHold::MinStep:     return "min-step";
    case AlignHold::Dwell:       return "dwell";
    }
    return "none";
}

inline double alignLeadMs(double rawDelayMs, double shiftMs, double latencyMs, double delayMs)
{
    return rawDelayMs + shiftMs - latencyMs + delayMs;
}

// Plugin delay for the lead: the measurement when it succeeded, clamped; else the fallback.
// The plugin starts from 0 and keeps it when its own latency query fails or returns an
// invalid minimum, so the fallback is 0, not a typical figure: a guess here would put the
// lead off by that guess exactly when the plugin has nothing.
inline double alignClampDelayMs(const AlignParams &p, bool measured, double measuredMs)
{
    if (!measured || !std::isfinite(measuredMs)) return p.delayFallbackMs;
    return std::min(p.delayMaxMs, std::max(0.0, measuredMs));
}

// Headroom m of one microphone frame, from running times in ns:
//   m = refEndShiftedRt - (micFrameStartRt + delay - L + slack)
// Raising S moves refEndShiftedRt earlier by the same amount, so m falls by dS.
inline double alignHeadroomMs(int64_t refEndShiftedRtNs, int64_t micFrameStartRtNs,
                              double delayMs, double latencyMs, double slackMs = 10.0)
{
    return static_cast<double>(refEndShiftedRtNs - micFrameStartRtNs) / 1.0e6
           - (delayMs - latencyMs + slackMs);
}

struct AlignInput {
    bool   locked        = false;           // the estimator holds a LOCK
    double rawDelayMs    = 0.0;             // D_raw of that lock
    bool   latencyKnown  = false;           // L measured
    double latencyMs     = 0.0;
    double delayMs       = 10.0;            // plugin delay (alignClampDelayMs)
    double shiftMs       = 0.0;             // S in effect now
    bool   headroomKnown = false;           // m10s / m1s hold samples
    double m10sMs        = 0.0;
    double m1sMs         = 0.0;
    double sinceChangeMs = kAlignNeverMs;   // since the last applied change
    bool   forced        = false;           // a forced shift is in effect
    double capLatchMs    = -1.0;            // ceiling latched by a back-off (AlignGuard::latchMs), < 0 = none
};

struct AlignDecision {
    bool      set = false;                  // true: move the shift to shiftMs (ABSOLUTE, not a delta)
    double    shiftMs = 0.0;
    AlignHold hold = AlignHold::None;
    bool      capped = false;               // set, but below S* (headroom / latch / max shift)
    double    leadBeforeMs = 0.0;           // lead at the current shift
    double    leadAfterMs = 0.0;            // lead at the shift considered (valid once past the band check)
    double    wantMs = 0.0;                 // S* after rounding and clamping, before the headroom cap
    bool      latchLimited = false;         // a NoHeadroom hold whose binding limit was the back-off ceiling, not the data
};

inline AlignDecision decideShift(const AlignParams &p, const AlignInput &in)
{
    AlignDecision d;
    auto hold = [&d](AlignHold h) { d.hold = h; return d; };

    if (p.mode == AlignMode::Off) return hold(AlignHold::Off);
    if (in.forced) return hold(AlignHold::Forced);
    if (!in.locked || !std::isfinite(in.rawDelayMs) || !std::isfinite(in.shiftMs)) return hold(AlignHold::NotLocked);
    if (!in.latencyKnown || !std::isfinite(in.latencyMs) || !std::isfinite(in.delayMs)) return hold(AlignHold::LUnknown);

    d.leadBeforeMs = alignLeadMs(in.rawDelayMs, in.shiftMs, in.latencyMs, in.delayMs);
    const bool high = d.leadBeforeMs > p.leadHighMs;
    if (high && !p.allowNeg) return hold(AlignHold::LeadHigh);
    if (!high && d.leadBeforeMs >= p.lowEdgeMs) return hold(AlignHold::InBand);

    // S* is a function of D_raw alone, never of the current S (open loop). Whole ms.
    const double raw = std::floor(p.targetMs + in.latencyMs - in.delayMs - in.rawDelayMs + 0.5);
    if (raw < 0.0 && !p.allowNeg) return hold(AlignHold::NegDisabled);
    // The clamps bound what the controller CHOOSES; they never pull S back. The drift rule's lower
    // bound is wider (-driftMaxShiftMs; its raises stop at maxShiftMs as these do), so a lock that
    // arrives late can find S below the lower clamp: at S = -200 a lead-high S* of -225 clamped to
    // -150 would be a RAISE of a reference that is already too early. Widened by the S in effect, each
    // clamp can at most stop S where it is (a min-step hold), so S never moves against the sign of
    // S* - S; the upper one is kept the same way although the drift rule no longer takes S above it.
    const double lo = std::min(p.allowNeg ? p.minNegShiftMs : 0.0, in.shiftMs);
    const double hi = std::max(p.maxShiftMs, in.shiftMs);
    double want = std::min(std::max(raw, lo), hi);
    d.wantMs = want;
    bool limited = raw > hi;

    bool byLatch = false;      // the ceiling, not the data, is what held the raise back
    if (want > in.shiftMs) {   // a RAISE must fit in the data that physically exists
        if (!in.headroomKnown) return hold(AlignHold::NoHeadroom);
        const double headCap = in.shiftMs + std::min(in.m10sMs, in.m1sMs) - p.marginMs;
        double cap = headCap;
        if (in.capLatchMs >= 0.0) cap = std::min(cap, in.capLatchMs);
        if (want > cap) { want = cap; limited = true; byLatch = cap < headCap; }
        if (want <= in.shiftMs) {   // the cap leaves nothing to raise
            d.latchLimited = byLatch;
            return hold(AlignHold::NoHeadroom);
        }
    }
    d.leadAfterMs = alignLeadMs(in.rawDelayMs, want, in.latencyMs, in.delayMs);
    if (limited && d.leadAfterMs < p.cappedLeadMinMs) {
        d.latchLimited = byLatch;
        return hold(AlignHold::NoHeadroom);
    }

    if (std::fabs(want - in.shiftMs) < p.minStepMs) return hold(AlignHold::MinStep);
    if (in.sinceChangeMs < p.dwellS * 1000.0) return hold(AlignHold::Dwell);

    d.set = true;
    d.shiftMs = want;
    d.capped = limited;
    return d;
}

// True when a LOCKED controller can no longer follow a reference that keeps falling behind (D_raw
// growing, S* falling): S stands at or below the lower clamp, or less than one minimum step above
// it, so every lower S* ends in a min-step hold. The drift rule goes on lowering S there
// (decideDrift); everywhere else under a lock the controller owns S alone. With negative shifts
// switched off there is no lower clamp to be pinned at, and the drift rule may not go below 0 either.
inline bool alignControllerPinnedLow(const AlignParams &p, double shiftMs)
{
    return p.allowNeg && shiftMs - p.minNegShiftMs < p.minStepMs;
}

// ---------------------------------------------------------------------------------
// decideBackoff -- the guard

struct BackoffInput {
    bool   forced         = false;          // a forced shift is in effect: no controller action
    double shiftMs        = 0.0;            // S in effect now (or pending)
    bool   refFresh       = false;          // the reference delivered recently
    bool   latencyKnown   = false;
    bool   headroomKnown  = false;          // m1s holds samples
    double m1sMs          = 0.0;
    double sinceBackoffMs = kAlignNeverMs;  // since the last back-off
    double capLatchMs     = -1.0;           // latch so far, < 0 = none
};

struct BackoffDecision {
    bool   act = false;
    double newShiftMs = 0.0;                // lower S to this, urgently (bypasses dwell)
    double capLatchMs = -1.0;               // ceiling for the rest of the build
    double reduceMs = 0.0;
};

// True when this tick's reading says the shift outruns the data: the guard may act, the
// headroom is known and below the trigger. One tick of it is not yet a reason (AlignGuard).
inline bool alignBackoffLow(const AlignParams &p, const BackoffInput &in)
{
    if (p.mode != AlignMode::On || in.forced) return false;
    if (!(in.shiftMs > 0.0) || !in.refFresh || !in.latencyKnown || !in.headroomKnown) return false;
    return std::isfinite(in.m1sMs) && in.m1sMs < p.backoffTriggerMs;
}

// The arithmetic of ONE back-off, given a reading that is already believed (AlignGuard
// debounces; this does not).
inline BackoffDecision decideBackoff(const AlignParams &p, const BackoffInput &in)
{
    BackoffDecision b;
    b.capLatchMs = in.capLatchMs;
    if (!alignBackoffLow(p, in)) return b;
    if (in.sinceBackoffMs < p.backoffGapMs) return b;   // the 1 s window still holds the pre-change samples

    b.reduceMs = p.marginMs - in.m1sMs;                 // brings m1s back to the margin
    b.newShiftMs = std::max(0.0, in.shiftMs - b.reduceMs);
    b.capLatchMs = in.capLatchMs >= 0.0 ? std::min(in.capLatchMs, b.newShiftMs) : b.newShiftMs;
    b.act = true;
    return b;
}

// ---------------------------------------------------------------------------------
// AlignGuard -- the guard's memory: the debounce streak, the rate limit and the ceiling

// Why a streak and not the latest reading: m1s is a 1 s minimum of per-buffer samples, so
// ONE late reference buffer (a delivery stall, a scheduler hiccup) holds it low for 1 s plus
// the 200 ms the headroom meter keeps sampling a silent reference, i.e. for at most 3 ticks
// 500 ms apart. Treating that as a shortage cut S by (margin - the dip) and latched it:
// a 100 ms stall took a working 275 ms shift to 180 and the echo came back. A real
// shortage stays: the data is not there on every tick. The cut is sized from the LEAST
// negative reading of the streak, the deficit that persisted, not the worst sample.
//
// The ceiling a back-off latches is only as good as the timeline it was measured on: the
// owner releases it on a reset and on a re-lock to a different delay, and it lapses on its
// own after capLatchTtlS, so a transient cannot disable the controller for the whole call.
// Single thread (the worker); times in ms from one monotonic clock.
class AlignGuard {
public:
    // One call per worker tick. `in.capLatchMs` and `in.sinceBackoffMs` are filled in here.
    BackoffDecision tick(const AlignParams &p, BackoffInput in, int64_t nowMs)
    {
        in.capLatchMs = latchMs(p, nowMs);
        in.sinceBackoffMs = m_lastBackoffMs >= 0 ? static_cast<double>(nowMs - m_lastBackoffMs) : kAlignNeverMs;
        BackoffDecision none;
        none.capLatchMs = in.capLatchMs;
        if (!alignBackoffLow(p, in)) { m_run = 0; return none; }   // any tick that does not qualify ends the streak
        m_worst = m_run == 0 ? in.m1sMs : std::max(m_worst, in.m1sMs);
        ++m_run;
        if (m_run < p.backoffTicks) return none;
        in.m1sMs = m_worst;
        const BackoffDecision b = decideBackoff(p, in);
        if (b.act) {
            m_run = 0;
            m_lastBackoffMs = nowMs;
            m_latch = b.capLatchMs;
            m_latchAtMs = nowMs;
        }
        return b;
    }

    // The ceiling in force at `nowMs`, or -1 (none, released, or lapsed).
    double latchMs(const AlignParams &p, int64_t nowMs) const
    {
        if (m_latch < 0.0) return -1.0;
        if (static_cast<double>(nowMs - m_latchAtMs) >= p.capLatchTtlS * 1000.0) return -1.0;
        return m_latch;
    }
    // True when a ceiling was in force and is now gone.
    bool releaseLatch(const AlignParams &p, int64_t nowMs)
    {
        const bool had = latchMs(p, nowMs) >= 0.0;
        m_latch = -1.0;
        return had;
    }
    // A new timeline: nothing measured on the old one applies.
    bool reset(const AlignParams &p, int64_t nowMs)
    {
        const bool had = releaseLatch(p, nowMs);
        m_run = 0;
        m_lastBackoffMs = -1;
        return had;
    }
    int streak() const { return m_run; }

private:
    int     m_run = 0;                 // consecutive qualifying ticks
    double  m_worst = 0.0;             // the least negative m1s of the streak
    int64_t m_lastBackoffMs = -1;
    double  m_latch = -1.0;
    int64_t m_latchAtMs = 0;
};

// ---------------------------------------------------------------------------------
// A shift request in ONE 64-bit word

// The worker and the reference re-open (a pool thread) both ask the reference probe for a
// shift; the probe reads on a streaming thread. As three separate atomics a reader could
// combine the shift of one request with the urgency of another. One word cannot be torn:
//   bits  0..24  shift in microseconds, biased by 2^24 (so a pending word is never 0)
//   bit   25     urgent: apply at the next buffer
//   bits 26..63  the monotonic ms at which it was asked (the 4 s timeout counts from here)
// A word of 0 means "nothing pending".
constexpr int64_t kAlignReqBias = 1LL << 24;

struct AlignRequest {
    int64_t shiftNs = 0;
    bool    urgent = false;
    int64_t sinceMs = 0;
};

inline uint64_t alignPackRequest(int64_t shiftNs, bool urgent, int64_t sinceMs)
{
    int64_t us = shiftNs >= 0 ? (shiftNs + 500) / 1000 : -((-shiftNs + 500) / 1000);
    us = std::min(kAlignReqBias - 1, std::max(-(kAlignReqBias - 1), us));   // +-16.7 s, far beyond any shift
    const uint64_t since = static_cast<uint64_t>(std::max<int64_t>(0, sinceMs)) & ((1ULL << 38) - 1);
    return (since << 26) | (urgent ? (1ULL << 25) : 0ULL) | static_cast<uint64_t>(us + kAlignReqBias);
}

inline AlignRequest alignUnpackRequest(uint64_t word)
{
    AlignRequest r;
    r.shiftNs = (static_cast<int64_t>(word & 0x1FFFFFFULL) - kAlignReqBias) * 1000;
    r.urgent = ((word >> 25) & 1ULL) != 0;
    r.sinceMs = static_cast<int64_t>(word >> 26);
    return r;
}

// ---------------------------------------------------------------------------------
// Observe mode's "would shift" line

// The actuator never moves in observe mode, so the same answer comes back every estimate.
// Say it when it moved by a real step (a whole-ms wobble of a locked delay is not one), or
// once a minute so a long log still carries it. lastShiftMs NaN = never said.
inline bool alignWouldLogDue(double lastShiftMs, int64_t lastLogMs, double shiftMs, int64_t nowMs, double minStepMs)
{
    if (std::isnan(lastShiftMs)) return true;
    if (std::fabs(shiftMs - lastShiftMs) >= minStepMs) return true;
    return nowMs - lastLogMs >= 60000;
}

// ---------------------------------------------------------------------------------
// HeadroomMin -- sliding minimum of the per-frame headroom

// Monotonic-queue sliding minimum over the last `windowMs`: a sample is in the window
// while now - t < windowMs. Fixed storage allocated once (it is fed from a streaming
// thread); when it fills up, the newest sample is MERGED into the tail (lower value, later
// time), which can only make the minimum lower and longer-lived, never higher. Single
// thread: the caller publishes the results through atomics.
class SlidingMin {
public:
    explicit SlidingMin(int64_t windowMs, size_t capacity = 4096)
        : m_window(windowMs), m_buf(capacity < 2 ? 2 : capacity) {}

    void push(int64_t tMs, double v)
    {
        if (!std::isfinite(v)) return;
        if (m_count > 0 && tMs < at(m_count - 1).t) tMs = at(m_count - 1).t;   // a clock stepping back
        expire(tMs);
        while (m_count > 0 && at(m_count - 1).v >= v) --m_count;
        if (m_count == m_buf.size()) {
            Entry &tail = at(m_count - 1);
            tail.v = std::min(tail.v, v);
            tail.t = tMs;
            return;
        }
        at(m_count) = Entry{ tMs, v };
        ++m_count;
    }
    // False when the window holds no sample.
    bool value(int64_t nowMs, double &out)
    {
        expire(nowMs);
        if (m_count == 0) return false;
        out = at(0).v;
        return true;
    }
    void clear() { m_head = 0; m_count = 0; }

private:
    struct Entry { int64_t t; double v; };
    Entry &at(size_t i) { return m_buf[(m_head + i) % m_buf.size()]; }
    void expire(int64_t nowMs)
    {
        while (m_count > 0 && nowMs - at(0).t >= m_window) {
            m_head = (m_head + 1) % m_buf.size();
            --m_count;
        }
    }

    int64_t m_window;
    std::vector<Entry> m_buf;
    size_t m_head = 0;
    size_t m_count = 0;
};

class HeadroomMin {
public:
    HeadroomMin() : m_1s(1000), m_10s(10000) {}
    void push(int64_t nowMs, double mMs) { m_1s.push(nowMs, mMs); m_10s.push(nowMs, mMs); }
    bool min1s(int64_t nowMs, double &out) { return m_1s.value(nowMs, out); }
    bool min10s(int64_t nowMs, double &out) { return m_10s.value(nowMs, out); }
    void clear() { m_1s.clear(); m_10s.clear(); }

private:
    SlidingMin m_1s;
    SlidingMin m_10s;
};

// ---------------------------------------------------------------------------------
// The drift rule -- keep the reference's margin where the timeline started, lock or no lock

// Why (field log, TalQ 1.0.6, one ~10 min call on loudspeakers): the canceller removed the echo for
// 4.5 minutes and then stopped for good. The estimator never locked: every summary said NOCOUPLING,
// yet the echo was real (about -14.5 dB speaker to mic) and its correlation peak was simply
// ambiguous (z up to 45, psr never above 2.27). So decideShift never moved, while the headroom m
// (how far ahead of the microphone the newest reference audio is) fell in a 10 ms staircase at about
// -9 ms per minute (~150 ppm): +30 at the start, -10 at 09:27:28 -- the edge, since m carries a 10 ms
// slack -- and -60 at the end. The leak began in the same 20 s. Probable cause: the pipeline runs on
// the USB microphone's clock, the loopback source counts samples on the render device's clock and is
// only re-synced after its whole 500 ms ring (audiobasesrc "skew" slaving), so its labels walk away
// from the microphone's at the rate the two crystals differ.
//
// What a drift does, in the quantities at the top of this file: the labels fall behind by r*t, so
// D_raw GROWS by r*t and m FALLS by r*t -- lead + m stays constant. Moving the labels later by r*t
// (S -= r*t) puts both back where they were. So the rule holds the margin the timeline started with
// (the state that was cancelling) rather than a target: without a lock the lead is unknown, and the
// start is the one state known to work. Which crystal is faster is arbitrary; the mirror case raises
// m and erodes the lead, and is answered with a positive shift into the headroom the drift grew.
//
// How it reads the margin. The worker feeds m1s + S once per tick (S in effect, and only once the 1 s
// minimum holds post-change samples only): the margin on the RAW labels, which does not move when S
// moves, so the rule is open loop like decideShift (the same raw reading after its own correction
// gives hold). The reading is a staircase of 10 ms quanta that flickers by one quantum for about a
// minute at each transition, and one late reference buffer dips m1s for up to 3 ticks. So the ticks
// are folded into 10 s buckets (their median) and a change counts only when THREE buckets in a row
// each ask for at least the trigger (two quanta), in the same direction; the smallest of the three
// is what gets corrected.
//
// The floor. That trigger is relative to the start: a slide costs about two quanta of margin before
// the first correction (the field replay: +30 -> +10). A timeline that starts at +10 would sit at the
// canceller's -10 edge for about 30 s of every 2 min. So when the newest bucket's margin (with S in
// effect) is at or below driftFloorMs AND a full quantum under the baseline, ONE quantum is corrected
// on that one bucket. Only downward (the edge is below), only one quantum (one bucket may be flicker,
// and a quantum too many is 10 ms of lead, not an echo), and not when that bucket stands more than
// driftStepMs from the one before it: that may be a step, and the next bucket says so.
//
// What it does not chase: a STEP (consecutive buckets more than driftStepMs apart, faster than any
// clock) is not a drift. The loopback's own re-sync after a whole ring is one, and it gives back the
// drift being corrected, so a step TOWARD the baseline drops that much of the correction (never past
// the baseline); any other step is absorbed into a new baseline and S is left alone.
//
// Who owns S. With a LOCKED estimator decideShift does (D_raw carries the drift), so the rule stands
// down -- until the next timeline, because the tracker keeps a lock that long (known limit: a lock that
// goes stale while only ambiguous windows follow leaves a drift uncorrected). ONE exception: the
// controller's lower clamp is minNegShiftMs, this rule's is -driftMaxShiftMs. A lock that arrives after
// the rule took S near or below that clamp (a call longer than ~17 min at 150 ppm) would end all drift
// correction, so while the controller is pinned there (alignControllerPinnedLow) the rule goes on
// LOWERING S; a raise stays the controller's, which can still make one -- a step's give-back too (the
// re-sync that gives the drift back moves D_raw as well, and the controller re-locks on it). Nor does
// it lower S past what the lock's lead can take: with L known the worker passes that lead in, and a
// lowering that would leave it under lowEdgeMs is refused. Under a live lock a real drift raised the
// lead by as much as it lowered the margin, so a genuine correction passes; a stale lock (the tracker
// keeps one through ambiguous windows), or a margin that fell because the reference arrives later
// rather than because its labels drifted, does not -- there the lowering would only drive the
// controller to raise S back, and each of those moves is a label step for the canceller. A change the
// controller or the guard makes re-bases the rule on the state that change chose (rebase). A new
// timeline resets.
class DriftKeeper {
public:
    static constexpr int64_t kBucketMs = 10000;   // ticks are folded into 10 s buckets ...
    static constexpr int     kMinFill  = 10;      // ... of at least 10 readings (5 s of 500 ms ticks)
    static constexpr int     kTicksCap = 64;
    static constexpr int     kKeep     = 4;       // three for a decision, one before them for a step

    // One margin reading on the RAW labels (m1s + S, ms) with the S in effect; ms from one monotonic clock.
    void push(const AlignParams &p, int64_t nowMs, double rawMarginMs, double shiftMs)
    {
        if (!std::isfinite(rawMarginMs) || !std::isfinite(shiftMs)) return;
        if (m_fill > 0 && nowMs - m_bucketStartMs >= kBucketMs) closeBucket(p);
        if (m_fill == 0) m_bucketStartMs = nowMs;
        if (m_fill < kTicksCap) m_ticks[m_fill++] = rawMarginMs;
        if (!m_hasBase && m_count >= 3 && !m_stepPending) {   // the first three buckets of a timeline (or of a re-base)
            m_baseLevel = median3();
            m_baseShift = m_haveIntended ? m_intended : shiftMs;   // a re-base names the S it holds
            m_haveIntended = false;
            m_hasBase = true;
            m_baseAtMs = nowMs;
            m_actionMs = nowMs;
            m_levelAtAction = m_baseLevel;
        }
    }

    // Somebody else moved S (the controller, the guard), or a step was dealt with: hold the state S
    // now stands for from here on. The level is the median of the last three buckets when there are
    // three, else the baseline is formed again from the next three.
    void rebase(double shiftMs, int64_t nowMs)
    {
        m_stepPending = false;
        m_actionMs = nowMs;
        if (m_count >= 3) {
            m_baseLevel = median3();
            m_baseShift = shiftMs;
            m_hasBase = true;
            m_baseAtMs = nowMs;
            m_levelAtAction = m_baseLevel;
        } else {
            m_hasBase = false;
            m_intended = shiftMs;
            m_haveIntended = true;
        }
    }
    // The rule's own correction was requested: the baseline stays (the level is S-invariant).
    void noteCorrection(double levelMs, int64_t nowMs)
    {
        m_actionMs = nowMs;
        m_levelAtAction = levelMs;
    }
    // A new timeline: nothing measured on the old one applies.
    void reset() { *this = DriftKeeper(); }

    bool    hasBase() const { return m_hasBase; }
    double  baseLevelMs() const { return m_baseLevel; }
    double  baseShiftMs() const { return m_baseShift; }
    int64_t lastActionMs() const { return m_actionMs; }
    double  levelAtActionMs() const { return m_levelAtAction; }
    int     buckets() const { return m_count; }
    // i = 0 the newest closed bucket, 1 the one before, ...
    double  bucket(int i) const { return m_meds[static_cast<size_t>(i)]; }
    bool    stepPending() const { return m_stepPending; }
    double  stepMs() const { return m_stepMs; }
    // Average margin change since the baseline, ms per minute (false before a baseline and 60 s).
    bool rateMsPerMin(int64_t nowMs, double &out) const
    {
        if (!m_hasBase || m_count < 3 || nowMs - m_baseAtMs < 60000) return false;   // too short for a rate
        out = (median3() - m_baseLevel) / (static_cast<double>(nowMs - m_baseAtMs) / 60000.0);
        return true;
    }

private:
    double median3() const
    {
        const double a = m_meds[0], b = m_meds[1], c = m_meds[2];
        return std::max(std::min(a, b), std::min(std::max(a, b), c));
    }
    void closeBucket(const AlignParams &p)
    {
        const int n = m_fill;
        m_fill = 0;
        if (n < kMinFill) return;                  // a bucket the gaps emptied is no reading
        std::sort(m_ticks, m_ticks + n);
        const double med = m_ticks[(n - 1) / 2];   // the lower median: stays on the 10 ms grid
        for (int i = kKeep - 1; i > 0; --i) m_meds[static_cast<size_t>(i)] = m_meds[static_cast<size_t>(i - 1)];
        m_meds[0] = med;
        if (m_count < kKeep) ++m_count;
        // A step: the two newest both differ from the one before them by more than driftStepMs, the
        // same way. One bucket alone may straddle it; two cannot both be flicker.
        if (m_count >= 3) {
            const double a = m_meds[2], b = m_meds[1], c = m_meds[0];
            const double db = b - a, dc = c - a;
            if (std::fabs(db) > p.driftStepMs && std::fabs(dc) > p.driftStepMs && (db > 0) == (dc > 0)) {
                m_stepMs = std::fabs(db) < std::fabs(dc) ? db : dc;
                m_stepPending = true;
                m_count = 2;                       // the pre-step bucket is history
                if (!m_hasBase) m_stepPending = false;   // nothing corrected yet: the baseline forms after it
            }
        }
    }

    double  m_ticks[kTicksCap] = {};
    int     m_fill = 0;
    int64_t m_bucketStartMs = 0;
    double  m_meds[kKeep] = {};
    int     m_count = 0;
    bool    m_hasBase = false;
    double  m_baseLevel = 0.0, m_baseShift = 0.0;
    int64_t m_baseAtMs = 0;
    bool    m_haveIntended = false;
    double  m_intended = 0.0;
    int64_t m_actionMs = 0;
    double  m_levelAtAction = 0.0;
    bool    m_stepPending = false;
    double  m_stepMs = 0.0;
};

enum class DriftHold {
    None,        // not a hold: the decision is a Set (or a step to deal with)
    Off,         // mode off
    Forced,      // a forced shift is in effect
    Locked,      // the estimator holds a lock: decideShift owns S (all of it, or the raise asked for here,
                 // or a lowering that would leave the lock's lead under lowEdgeMs)
    NoBase,      // fewer than three buckets since the timeline (or the last re-base) began
    InBand,      // the three newest buckets do not all ask for the trigger, the same way (and no floor)
    Dwell,       // too soon after the rule's previous action
    Limited,     // the rate cap, the bound (0 with negative shifts off, maxShiftMs above), the headroom
                 // or a back-off ceiling leave less than the trigger
};

inline const char *driftHoldName(DriftHold h)
{
    switch (h) {
    case DriftHold::None:    return "none";
    case DriftHold::Off:     return "off";
    case DriftHold::Forced:  return "forced";
    case DriftHold::Locked:  return "locked";
    case DriftHold::NoBase:  return "no-base";
    case DriftHold::InBand:  return "in-band";
    case DriftHold::Dwell:   return "dwell";
    case DriftHold::Limited: return "limited";
    }
    return "none";
}

struct DriftInput {
    bool    forced        = false;   // a forced shift is in effect
    bool    locked        = false;   // the estimator holds a lock
    double  shiftMs       = 0.0;     // S in effect now
    bool    headroomKnown = false;   // m1s / m10s hold samples
    double  m1sMs         = 0.0;
    double  m10sMs        = 0.0;
    double  capLatchMs    = -1.0;    // a back-off ceiling (AlignGuard::latchMs), < 0 = none
    int64_t nowMs         = 0;
    // Beside a lock only: the controller's lead at the S in effect (alignLeadMs of the lock's D_raw),
    // when L is known. Unknown = no lead limit on a lowering.
    bool    leadKnown     = false;
    double  leadMs        = 0.0;
};

struct DriftDecision {
    bool      set = false;           // move S to shiftMs (ABSOLUTE)
    double    shiftMs = 0.0;
    DriftHold hold = DriftHold::None;
    bool      step = false;          // a step: the caller re-bases on shiftMs when set, else on S, whatever the mode
    double    stepMs = 0.0;          // its size on the raw margin (+ = the margin jumped up)
    double    levelMs = 0.0;         // the raw margin the correction answers (DriftKeeper::noteCorrection)
    double    slideMs = 0.0;         // margin change since the rule's last action ...
    double    sinceS = 0.0;          // ... over this long
    double    ppm = 0.0;             // ... as a clock rate (negative: the reference falls behind)
    bool      capped = false;        // set, but smaller than asked (rate cap, bound, headroom, ceiling)
};

// A raise (S up, labels earlier) uses up headroom: it must leave the margin at or above 0 (the
// 10 ms slack inside m stays; the guard's trigger is -5) and stay under a back-off ceiling.
inline double driftRaiseCap(const DriftInput &in)
{
    double cap = in.shiftMs + std::floor(std::min(in.m1sMs, in.m10sMs));
    if (in.capLatchMs >= 0.0) cap = std::min(cap, in.capLatchMs);
    return cap;
}

inline DriftDecision decideDrift(const AlignParams &p, const DriftKeeper &k, const DriftInput &in)
{
    DriftDecision d;
    auto hold = [&d](DriftHold h) { d.hold = h; return d; };

    if (p.mode == AlignMode::Off) return hold(DriftHold::Off);
    if (in.forced) return hold(DriftHold::Forced);
    // Under a lock the controller owns S, except where it is pinned at its lower clamp and cannot
    // follow the drift any lower: there this rule still lowers S (a raise is refused further down, and
    // so is a lowering the lock's lead cannot take).
    const bool beside = in.locked && alignControllerPinnedLow(p, in.shiftMs);
    if (in.locked && !beside) return hold(DriftHold::Locked);
    if (!std::isfinite(in.shiftMs)) return hold(DriftHold::NoBase);

    // A step is never chased. Toward the baseline it is the source giving back a drift this rule was
    // correcting (its re-sync after a whole ring): drop that much of the correction, never past the
    // baseline. Any other step only re-bases (the caller does that whatever this returns).
    if (k.stepPending()) {
        d.step = true;
        d.stepMs = k.stepMs();
        const double own = k.hasBase() ? in.shiftMs - k.baseShiftMs() : 0.0;   // the correction in effect
        if (own != 0.0 && (d.stepMs > 0.0) != (own > 0.0)) {
            double to = std::floor(in.shiftMs + d.stepMs + 0.5);
            to = own < 0.0 ? std::min(to, k.baseShiftMs()) : std::max(to, k.baseShiftMs());
            // Beside a lock a give-back that RAISES S is the controller's as well: the re-sync moved
            // D_raw too, so it re-locks there and makes the raise itself. Still reported as a step
            // (d.step), so the caller re-bases on S and the step is not seen again.
            if (beside && to > in.shiftMs) { d.hold = DriftHold::Locked; return d; }
            if (to > in.shiftMs) to = in.headroomKnown ? std::min(to, driftRaiseCap(in)) : in.shiftMs;
            if (std::fabs(to - in.shiftMs) >= 1.0 && (to > in.shiftMs) == (d.stepMs > 0.0)) {
                d.set = true;
                d.shiftMs = to;
            }
        }
        return d;
    }
    if (!k.hasBase() || k.buckets() < 3) return hold(DriftHold::NoBase);

    // Each of the three newest buckets on its own: the change of S that would put the margin back on
    // the baseline. All three must ask for at least the trigger, the same way; the smallest is taken.
    double want = 0.0;
    bool three = true;
    for (int i = 0; i < 3; ++i) {
        const double w = k.baseShiftMs() + (k.bucket(i) - k.baseLevelMs()) - in.shiftMs;
        if (!(std::fabs(w) >= p.driftTriggerMs) || (i > 0 && (w > 0.0) != (want > 0.0))) { three = false; break; }
        if (i == 0 || std::fabs(w) < std::fabs(want)) {
            want = w;
            d.levelMs = k.bucket(i);
        }
    }
    double least = p.driftTriggerMs;   // the smallest change worth making
    if (!three) {
        // The floor: the newest bucket alone, when the margin in effect is nearly used up. One quantum,
        // downward only, and not on a bucket that may be the first of a step.
        const double w0 = k.baseShiftMs() + (k.bucket(0) - k.baseLevelMs()) - in.shiftMs;
        const bool low = k.bucket(0) - in.shiftMs <= p.driftFloorMs && w0 <= -p.driftQuantumMs
                         && std::fabs(k.bucket(0) - k.bucket(1)) <= p.driftStepMs;
        if (!low) return hold(DriftHold::InBand);
        want = -p.driftQuantumMs;
        d.levelMs = k.bucket(0);
        least = p.driftQuantumMs;
    }
    if (beside && want > 0.0) return hold(DriftHold::Locked);   // a raise is the controller's, and it can make one
    const double sinceMs = static_cast<double>(in.nowMs - k.lastActionMs());
    d.slideMs = d.levelMs - k.levelAtActionMs();
    d.sinceS = sinceMs / 1000.0;
    d.ppm = sinceMs > 0.0 ? d.slideMs / sinceMs * 1.0e6 : 0.0;
    if (sinceMs < p.driftDwellS * 1000.0) return hold(DriftHold::Dwell);

    // The rate cap: no clock this rule is meant for moves more than driftMaxPpm.
    const double rateCap = p.driftMaxPpm * 1.0e-6 * sinceMs;
    double step = want;
    if (std::fabs(step) > rateCap) { step = step > 0.0 ? rateCap : -rateCap; d.capped = true; }
    double to = std::floor(in.shiftMs + step + 0.5);
    // TALQ_AEC_ALIGN_MAX_SHIFT_MS binds the rule's raises the way ALLOW_NEG binds its lowerings (a
    // "limited" hold at that bound), so the operator's ceiling holds for every actor. Widened by the S
    // in effect, like decideShift's clamps: the bound stops a raise, it never pulls S down.
    const double ceilS = std::max(std::min(p.driftMaxShiftMs, p.maxShiftMs), in.shiftMs);
    if (to > ceilS) { to = ceilS; d.capped = true; }
    // TALQ_AEC_ALIGN_ALLOW_NEG=0 is the operator's switch against negative shifts: it binds this rule
    // too (a "limited" hold at 0), not only the controller.
    const double floorS = p.allowNeg ? -p.driftMaxShiftMs : 0.0;
    if (to < floorS) { to = floorS; d.capped = true; }
    if (to > in.shiftMs) {
        if (!in.headroomKnown) return hold(DriftHold::Limited);
        const double cap = driftRaiseCap(in);
        if (to > cap) { to = cap; d.capped = true; }
    }
    if (!(std::fabs(to - in.shiftMs) >= least) || (to > in.shiftMs) != (want > 0.0))
        return hold(d.capped ? DriftHold::Limited : DriftHold::InBand);
    // Beside a lock a lowering lowers the controller's lead by as much: not under its lower edge, where
    // the controller would only raise S back (see "Who owns S" above).
    if (beside && in.leadKnown && in.leadMs + (to - in.shiftMs) < p.lowEdgeMs) return hold(DriftHold::Locked);
    d.set = true;
    d.shiftMs = to;
    return d;
}

// ---------------------------------------------------------------------------------
// MarginWarn -- say once that the reference no longer arrives in time and nothing will act

// The guard gives a POSITIVE shift back when the data runs out; with S <= 0 nothing reacts, and in
// the field log the margin sat past the edge for six minutes without a line. The condition must hold
// past the 10 s window, with the newest second short too: one late reference buffer holds m10s low
// for 10 s but m1s for at most 1.2 s. Once per timeline (reset with it).
class MarginWarn {
public:
    bool tick(const AlignParams &p, double shiftMs, bool known, double m1sMs, double m10sMs, int64_t nowMs)
    {
        const bool low = known && !(shiftMs > 0.0) && m10sMs < p.warnMarginMs && m1sMs < 0.0;
        if (!low) { m_sinceMs = -1; return false; }
        if (m_sinceMs < 0) m_sinceMs = nowMs;
        if (m_warned || static_cast<double>(nowMs - m_sinceMs) < p.warnHoldMs) return false;
        m_warned = true;
        return true;
    }
    void reset() { m_sinceMs = -1; m_warned = false; }
    bool warned() const { return m_warned; }

private:
    int64_t m_sinceMs = -1;
    bool    m_warned = false;
};

}  // namespace talq
