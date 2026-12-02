#pragma once
// Include what this header USES, not what its usual includer happens to drag
// in. It streams to qInfo()/qWarning() below, which needs <QDebug>: inside the
// talq target another header supplied QDebug transitively and hid the gap, so
// this compiled there and failed as "invalid use of incomplete type 'QDebug'"
// in talq-agc-test -- the one target that includes it on its own. A header
// that only builds via its neighbours is a trap for the next standalone user.
#include <QDebug>
#include <QString>
#include <gst/gst.h>

// Capture-leg (send) WebRTC DSP configuration, split out of PublishPipeline so
// the EXACT production configuration can be exercised by talq-agc-test without
// standing up a full webrtcbin pipeline or a live call. The caller decides the
// two booleans (from QSettings / the TALQ_FORCE_AGC env override); this only
// applies them to the element's properties.
//
// Property names, ranges and the gain-control-mode enum were verified against
// the deployed webrtcdsp (gst-inspect): target-level-dbfs 0-31 (default 3),
// compression-gain-db 0-90 (default 9), gain-control-mode adaptive-digital(1)
// / fixed-digital(2). AGC values follow the 2026-05-28 call-quality spec.
// CORRECTION (2026-12-02): the element ACCEPTS those AGC values but the library never
// applies them; only gain-control on/off has an effect. See the AGC block below.
namespace talq {

inline void configureCaptureDsp(GstElement *dsp, bool nsEnabled, bool agcEnabled,
                                bool aecEnabled = false,
                                const char *aecProbeName = "talq-aec-probe")
{
    if (!dsp)
        return;

    // echo-cancel (AEC). When enabled, the named webrtcechoprobe MUST already
    // exist in the process-global registry (brought up by SharedFarEndBus
    // BEFORE this publisher starts) — otherwise gst_webrtc_dsp_start fails
    // ("No echo probe found") and the call drops. The caller (CallManager)
    // guarantees that ordering and only passes aecEnabled=true once the bus is
    // PLAYING. delay-agnostic lets the APM self-estimate the cross-pipeline
    // capture↔playback delay (auto/harmless on AEC3 wap 1.x; load-bearing on
    // the legacy 0.3.x library). See docs/aec-design.md.
    //
    // CORRECTION (2026-10-30 study): the paragraph above describes the LEGACY library. In the
    // webrtcdsp build deployed here delay-agnostic and extended-filter are accepted but do
    // NOTHING, so neither helps the canceller find a late or early reference. It relies on the
    // reference timestamps the probe hands it, and getting the delay between the microphone and
    // that reference right is ours to do: see PublishPipeline's "AEC align" controller and
    // docs/aec-reference-alignment-plan.md.

    // Noise-suppression aggressiveness. We ship 2 (high); the ELEMENT'S OWN DEFAULT
    // IS 1 (moderate), and its documentation says increasing the level "will reduce
    // the noise level at the expense of a HIGHER SPEECH DISTORTION".
    //
    // That trade is now a suspect rather than a preference. A gain-invariant A/B on
    // 2026-08-12 measured our capture chain sitting 7.8 dB BELOW its own idle noise
    // floor while the far end was active — i.e. ducking the whole near-end signal,
    // not just the echo. High NS attenuates whatever it classifies as non-speech, and
    // in a quiet room the near-end IS mostly noise, so it is a plausible contributor.
    //
    // TALQ_NS_LEVEL makes it measurable without changing behaviour: absent => 2, the
    // shipping value. Nothing moves until a floor-checked, null-controlled sweep says
    // it should. (0=low 1=moderate 2=high 3=very-high, per GstWebrtcNoiseSuppressionLevel.)
    int nsLevel = 2;
    if (qEnvironmentVariableIsSet("TALQ_NS_LEVEL")) {
        bool ok = false;
        const int v = qEnvironmentVariable("TALQ_NS_LEVEL").toInt(&ok);
        if (ok && v >= 0 && v <= 3) {
            nsLevel = v;
            qInfo() << "configureCaptureDsp: TALQ_NS_LEVEL override — noise-suppression-level ="
                    << nsLevel << "(shipping default is 2/high; the element's own default is 1/moderate)";
        } else {
            qWarning() << "configureCaptureDsp: ignoring out-of-range TALQ_NS_LEVEL"
                       << qgetenv("TALQ_NS_LEVEL") << "— expected 0..3";
        }
    }

    if (aecEnabled) {
        g_object_set(dsp,
                     "echo-cancel",             TRUE,
                     "probe",                   aecProbeName,
                     "delay-agnostic",          TRUE,          // no-op in this plugin build (see above)
                     "extended-filter",         TRUE,          // no-op in this plugin build (see above)
                     "noise-suppression",       nsEnabled ? TRUE : FALSE,
                     "noise-suppression-level", nsLevel,
                     "high-pass-filter",        TRUE,          // voice-friendly rumble cut
                     "voice-detection",         FALSE,
                     nullptr);
    } else {
        // echo-cancel OFF — the safe default when no probe is available.
        g_object_set(dsp,
                     "echo-cancel",             FALSE,
                     "noise-suppression",       nsEnabled ? TRUE : FALSE,
                     "noise-suppression-level", nsLevel,
                     "high-pass-filter",        TRUE,          // voice-friendly rumble cut
                     "voice-detection",         FALSE,
                     nullptr);
    }

    if (agcEnabled) {
        // What we ASK for: bring quiet speakers up toward a -3 dBFS peak target
        // (target-level-dbfs=3) with at most 15 dB of digital boost
        // (compression-gain-db=15), adaptive-digital mode, and the hard limiter.
        //
        // CORRECTION (2026-12-02, read in the shipped sources: webrtcdsp 1.28.9 linked
        // against webrtc-audio-processing 1.3): NONE of those four values reaches the
        // library. gst_webrtc_dsp_setup copies target, compression gain and limiter into
        // the APM config but never the mode, and it never clears
        // gain_controller1.analog_gain_controller.enabled, which the library defaults to
        // true. With that set, AudioProcessingImpl::InitializeGainController1 skips our
        // three values and hands the gain to its own AgcManagerDirect, whose
        // SetupDigitalGainControl sets the digital stage itself: fixed-digital, a 2
        // (= -2 dBFS) target, the limiter on (the library's choice, not ours), and a 7 dB
        // compression gain to start. It then adapts that gain between 2 and 12 dB, and up
        // to 18 dB once clipping has lowered its mic-level ceiling. Its mic-level half never
        // reaches the device: webrtcdsp never gives it the device volume or applies the one
        // it recommends, so only that digital gain touches the signal. That half is not fully
        // inert, though. With no device volume fed back, AgcManagerDirect moves a virtual mic
        // level by itself (raised from 0 at startup, then moved by its own gain decisions and
        // lowered at each clipping event), and the APM reports every move to the AEC3 as an
        // echo-path gain change, which resets the AEC3's ERLE estimate. So AGC on/off also
        // changes how the AEC3 behaves, not only the gain after it. It runs after the AEC
        // and the library always tells it there is no echo (stream_has_echo is hard-coded
        // false), so it lifts whatever residual echo the AEC leaves, like any quiet
        // near-end, by the same gain. Changing the numbers below changes nothing; holding
        // or capping that gain needs our own gain stage or our own APM instance.
        g_object_set(dsp,
                     "gain-control",        TRUE,
                     "target-level-dbfs",   3,
                     "compression-gain-db", 15,
                     "limiter",             TRUE,
                     nullptr);
        // NOTE (2026-10-30 study): this plugin build never applies gain-control-mode, so the
        // setting below changes nothing. MADE PRECISE 2026-12-02: what runs is AgcManagerDirect,
        // the library's analog AGC, chosen by analog_gain_controller.enabled rather than by any
        // mode. Its mic-volume half never reaches the device (it still resets the AEC3's ERLE
        // estimate on each move, as described above) and it drives the digital stage in
        // fixed-digital mode with its own values, as described above. The call is kept, like
        // the values above, so the element still reports the intent.
        gst_util_set_object_arg(G_OBJECT(dsp),
                                "gain-control-mode", "adaptive-digital");
    } else {
        g_object_set(dsp, "gain-control", FALSE, nullptr);
    }
}

} // namespace talq
