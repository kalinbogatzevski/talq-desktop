#pragma once

#include <gst/gst.h>
#include <QByteArray>

// Makes the media server resend lost video to a receiver (#217 the camera, #247 the screen share).
// Janus files a whole RTCP packet from a receive-only peer under the stream its first report block
// names, and keeps packets for resending only once such a block gave it the round trip. GStreamer
// writes the audio block first, or none at all while a NACK is pending, so nothing was ever resent.
// The details are above the code, in SubscribeWebrtcSrc.cpp.

namespace talq::rtcpvideo {

// For the video stream `videoSsrc`: its report block goes first in every RTCP report, and a report
// without blocks gets one. Call it from rtpbin's "new-jitterbuffer" with that signal's jitterbuffer
// and session; the work is handed to the main thread. `who` starts the log line.
// TALQ_RTCP_VIDEO_FIRST=0 turns it off.
void install(GstElement *jitterbuffer, guint session, guint videoSsrc, const QByteArray &who);

} // namespace talq::rtcpvideo
