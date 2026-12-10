// webrtcbin's input clocksync, switched off for the sending pipelines.
//
// webrtcbin puts a clocksync with sync=TRUE in front of every input stream
// (gstwebrtcbin.c, _connect_input_stream), so that an upstream that is not live
// cannot push too early. Every source that feeds a sending webrtcbin here is live
// (camera and screen capture, the microphone, and the placeholder and test sources,
// all is-live), so there the clocksync only holds buffers: each one until its
// running time plus the upstream latency the clocksync last saw in a LATENCY query.
//
// What that did, measured 2026-12-10:
// - In the app: a camera turned on after the publisher's transport was up sent
//   about 8 of every 30 camera frames for the rest of the call ([MEDIA] camIn=30
//   txFps=7-8 encQDrop~22, no send cap, load L0). A camera on from the start sent
//   30. All four such late enables in that day's log did this.
// - In talq-call-test (TALQ_TEST_CAMERA_TOGGLE: a synthetic source, one layer):
//   the video clocksync read an upstream latency of min 200 ms and held each RTP
//   packet up to ~100 ms, 850-960 ms of every second in all. It did that on the
//   publisher's enc-queue streaming thread, the one thread that also runs the shared
//   convert/scale, the encoders and the payloaders, so the 3-buffer leaky queue in
//   front of it dropped the frames that arrived meanwhile. A camera on from the
//   start was not held there in any measurable way.
// With sync off: the harness passed 30 of 30 frames through that queue with no
// overrun, and the app sent 30 fps after a late camera enable (encQDrop=0).
//
// The screen-share pipeline has the same shape (live capture, a 3-buffer leaky
// queue before its encoder, its own webrtcbin), so it gets the same setting; it was
// not measured there. The audio input's clocksync is switched off too, so audio and
// video both leave as soon as they are encoded.
#pragma once

#include <gst/gst.h>
#include <QDebug>

namespace talq {

// Call right after creating a SENDING webrtcbin, before any input stream is linked:
// webrtcbin adds one clocksync per input stream as it links it, and this catches each
// one as it is added. `owner` names the pipeline in the log and must outlive it (pass
// a string literal).
inline void disableWebrtcbinInputClocksync(GstElement *webrtcbin, const char *owner)
{
    if (!webrtcbin) return;
    g_signal_connect(webrtcbin, "element-added",
                     G_CALLBACK(+[](GstBin *, GstElement *el, gpointer user) {
                         GstElementFactory *f = gst_element_get_factory(el);
                         if (f && g_strcmp0(GST_OBJECT_NAME(f), "clocksync") == 0) {
                             g_object_set(el, "sync", FALSE, nullptr);
                             qInfo().nospace() << static_cast<const char *>(user)
                                               << ": webrtcbin input " << GST_ELEMENT_NAME(el)
                                               << " set to sync=false (every source here is live)";
                         }
                     }),
                     const_cast<char *>(owner));
}

} // namespace talq
