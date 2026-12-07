#pragma once

#include <QByteArray>
#include <QString>

#include <functional>
#include <memory>

class QObject;

// "[AUDDEV]" call-log diagnostics: which audio endpoints Windows considers the defaults,
// and a watch that says when one of them changes. Read-only: nothing here opens a stream
// or changes a device. Windows only; elsewhere the functions return "n/a" / empty and the
// watch does not start.
//
// The query functions do COM work against the audio service, which can be slow while a
// device is arriving or leaving: call them OFF the Qt main thread (GStreamer's pool
// thread or a streaming thread). They initialise COM on the calling thread themselves.

namespace talq {

// The four default endpoints, capture and render for the console and communications
// roles, as one log fragment: friendly name, channel count and sample rate of the
// shared-mode mix format, the device's enumerator ("bus", e.g. USB, HDAUDIO, BTHENUM)
// and whether that is Bluetooth (bt=1 for an enumerator starting with "BTH").
QString describeDefaultAudioEndpoints();

// The friendly name of an endpoint, by its WASAPI id (as wasapi2src / wasapi2sink take
// it), or of the default console endpoint of that flow for an empty id. Empty when unknown.
QString audioEndpointFriendlyName(const QByteArray &endpointId, bool render);

// Calls onChange on context's thread (queued) whenever Windows changes a DEFAULT audio
// endpoint, with "render/console", "capture/comms" and so on. Windows reports a change
// once per role, so the caller debounces. start() and stop() on the same thread; stop()
// (also run by the destructor) guarantees onChange is not called afterwards.
class DefaultAudioDeviceWatch
{
public:
    DefaultAudioDeviceWatch();
    ~DefaultAudioDeviceWatch();
    DefaultAudioDeviceWatch(const DefaultAudioDeviceWatch &) = delete;
    DefaultAudioDeviceWatch &operator=(const DefaultAudioDeviceWatch &) = delete;

    bool start(QObject *context, std::function<void(const QString &what)> onChange);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

}  // namespace talq
