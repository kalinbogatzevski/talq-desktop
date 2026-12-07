#pragma once

#include <gst/gst.h>

#include <atomic>
#include <cstdint>
#include <cstring>

// Counting the playback sink's "Unexpected discontinuity in audio timestamps of +X,
// resyncing" warnings, per sink.
//
// GstAudioBaseSink (gstaudiobasesink.c, gst_audio_base_sink_get_alignment) reports a
// resync -- an audible skip or gap in what a peer says -- ONLY as a WARNING debug
// record (GST_WARNING_OBJECT). It is never posted on the bus, so a bus watch cannot
// see it. TalQ already routes every GStreamer debug record through its own log
// function (GstLogFunction.h), so that function hands each record to
// noteAudioSinkDebugRecord() below, which counts it on the sink that wrote it -- but
// only on a sink that carries a counter (attachAudioSinkDiscontCounter), i.e. the
// per-peer playback sinks. The owner reads the count on its own schedule.
//
// It counts only when the record reaches the log function: TalQ's log function is
// installed (not when GST_DEBUG_FILE is set) and the audiobasesink category logs at
// WARNING or above (GST_DEBUG=2, TalQ's default). audioSinkDiscontWatchActive() says
// whether both hold, so a log line can state it instead of reading 0 as "no skips".
//
// Header-only and Qt-free: GstLogFunction.h (and its test) includes it.

namespace talq {

inline GQuark audioSinkDiscontQuark()
{
    static const GQuark q = g_quark_from_static_string("talq-audiosink-discont");
    return q;
}

// Set by TalqGstLog::install() once its log function replaced GStreamer's default.
inline std::atomic<bool> &audioSinkDiscontHookInstalled()
{
    static std::atomic<bool> installed{false};
    return installed;
}

// Give the sink a counter (freed with the sink). Call before the sink starts streaming.
inline void attachAudioSinkDiscontCounter(GstElement *sink)
{
    if (!sink) return;
    g_object_set_qdata_full(G_OBJECT(sink), audioSinkDiscontQuark(), new std::atomic<uint64_t>(0),
                            [](gpointer p) { delete static_cast<std::atomic<uint64_t> *>(p); });
}

// The sink's count so far; 0 for a sink without a counter. Any thread; the caller holds a ref.
inline uint64_t audioSinkDiscontCount(GstElement *sink)
{
    if (!sink) return 0;
    auto *c = static_cast<std::atomic<uint64_t> *>(g_object_get_qdata(G_OBJECT(sink), audioSinkDiscontQuark()));
    return c ? c->load(std::memory_order_relaxed) : 0;
}

// Called by the log function for EVERY record it receives, on the thread that wrote it.
// Cheap for everything else: a level compare, then a category-name compare.
inline void noteAudioSinkDebugRecord(GstDebugCategory *category, GstDebugLevel level, GObject *object,
                                     GstDebugMessage *message)
{
    if (level != GST_LEVEL_WARNING || !object || !category) return;
    const gchar *cat = gst_debug_category_get_name(category);
    if (!cat || std::strcmp(cat, "audiobasesink") != 0) return;
    auto *c = static_cast<std::atomic<uint64_t> *>(g_object_get_qdata(object, audioSinkDiscontQuark()));
    if (!c) return;
    const gchar *text = gst_debug_message_get(message);
    static const char kPrefix[] = "Unexpected discontinuity";
    if (text && std::strncmp(text, kPrefix, sizeof(kPrefix) - 1) == 0)
        c->fetch_add(1, std::memory_order_relaxed);
}

// Whether a count of 0 means "no resyncs" rather than "not watched": the hook is
// installed and the audiobasesink category (or, before it exists, the default
// threshold) passes WARNING records.
inline bool audioSinkDiscontWatchActive()
{
    if (!audioSinkDiscontHookInstalled().load()) return false;
    GstDebugLevel threshold = gst_debug_get_default_threshold();
    GSList *all = gst_debug_get_all_categories();
    for (GSList *l = all; l; l = l->next) {
        auto *cat = static_cast<GstDebugCategory *>(l->data);
        if (g_strcmp0(gst_debug_category_get_name(cat), "audiobasesink") == 0) {
            threshold = gst_debug_category_get_threshold(cat);
            break;
        }
    }
    g_slist_free(all);
    return threshold >= GST_LEVEL_WARNING;
}

}  // namespace talq
