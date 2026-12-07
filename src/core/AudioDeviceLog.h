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

// The capture endpoint wasapi2src would open for this device id, looked at WITHOUT opening
// it (the ring pre-build asks before it builds, #130 part 2). Same choice as GStreamer
// 1.28's wasapi2 (gstwasapi2rbuf.cpp, gst_wasapi2_device_manager_create_ctx): an empty id,
// or the id of its "Default Audio Capture Device" entry, is the default CONSOLE capture
// endpoint; any other id (the device provider's device.id, IMMDevice::GetId) is the
// endpoint of that id. comms=true with an empty id is the default COMMUNICATIONS endpoint
// instead (the TALQ_MIC=comms path, CommsCaptureSource.h).
// Read from the endpoint's property store:
//  - the bus, PKEY_Device_EnumeratorName (GStreamer's "device.enumerator-name"): USB,
//    INTELAUDIO, HDAUDIO, BTHENUM, BTHHFENUM, ...
//  - the container, PKEY_Device_ContainerId (VT_CLSID): the physical device the endpoint
//    belongs to. Built-in endpoints, and a jack on the PC's own adapter, are in the PC's
//    container {00000000-0000-0000-FFFF-FFFFFFFFFFFF}. An endpoint that the PC's adapter
//    reaches over a link to another device reports THAT device's container
//    (KSPROPERTY_JACK_CONTAINERID; with Bluetooth audio offload the audio driver takes it
//    from the Bluetooth stack, IOCTL_BTHHFP_DEVICE_GET_CONTAINERID). On Intel SST offload
//    the Hands-Free endpoint's bus is INTELAUDIO, so only the container shows it is a
//    headset (seen on KALIN-YOGA9i, 2026-12-07, through this same property store).
// The verdict is talq::classifyRingCapture (RingPrebuildPolicy.h).
// Same threading rule as above: call it OFF the Qt main thread.
struct CaptureEndpointInfo {
    bool found = false;           // Windows gave the endpoint, and it is active (wasapi2src would open it)
    bool bluetoothBus = false;    // the bus starts with "BTH", as the bt= flag of the log above
    bool usbBus = false;          // the bus is "USB"
    bool containerKnown = false;  // PKEY_Device_ContainerId was read
    bool pcContainer = false;     // ...and it is the PC's own container
    QString bus;                  // empty when unknown
    QString container;            // "{...}", empty when unknown; for the log
    QString name;                 // friendly name, for the log
};
CaptureEndpointInfo describeCaptureEndpoint(const QByteArray &endpointId, bool comms);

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
