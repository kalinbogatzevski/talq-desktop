#include "core/AudioDeviceLog.h"

#include <QDebug>
#include <QObject>
#include <QStringList>

#if defined(_WIN32)

// INITGUID: the GUID and PROPERTYKEY constants below are defined (selectany) in this
// translation unit, as in WasapiDucking.cpp, so nothing depends on which import library
// carries them under MinGW.
#include <initguid.h>
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>

#include <atomic>
#include <mutex>

namespace talq {
namespace {

// COM for this thread, balanced. A thread already in another apartment (the Qt main
// thread is apartment-threaded) gets RPC_E_CHANGED_MODE, which is not balanced and still
// leaves COM usable.
struct ComScope {
    HRESULT hr;
    explicit ComScope(DWORD model) : hr(CoInitializeEx(nullptr, model)) {}
    ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

IMMDeviceEnumerator *createEnumerator()
{
    IMMDeviceEnumerator *en = nullptr;
    if (FAILED(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IMMDeviceEnumerator, reinterpret_cast<void **>(&en))))
        return nullptr;
    return en;
}

QString stringProperty(IPropertyStore *props, const PROPERTYKEY &key)
{
    QString out;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(props->GetValue(key, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
        out = QString::fromWCharArray(v.pwszVal);
    PropVariantClear(&v);
    return out;
}

QString deviceId(IMMDevice *dev)
{
    LPWSTR id = nullptr;
    QString out;
    if (SUCCEEDED(dev->GetId(&id)) && id) {
        out = QString::fromWCharArray(id);
        CoTaskMemFree(id);
    }
    return out;
}

QString friendlyName(IMMDevice *dev)
{
    IPropertyStore *props = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props)) || !props) return {};
    const QString name = stringProperty(props, PKEY_Device_FriendlyName);
    props->Release();
    return name;
}

// "Name" ch=2 rate=48000 bus=USB bt=0. Activating IAudioClient only reads the mix
// format; no stream is initialised or started.
QString describeEndpoint(IMMDevice *dev)
{
    QString name, bus;
    IPropertyStore *props = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
        name = stringProperty(props, PKEY_Device_FriendlyName);
        bus  = stringProperty(props, PKEY_Device_EnumeratorName);
        props->Release();
    }
    int channels = -1, rate = -1;
    IAudioClient *client = nullptr;
    if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                                reinterpret_cast<void **>(&client))) && client) {
        WAVEFORMATEX *wf = nullptr;
        if (SUCCEEDED(client->GetMixFormat(&wf)) && wf) {
            channels = wf->nChannels;
            rate = static_cast<int>(wf->nSamplesPerSec);
            CoTaskMemFree(wf);
        }
        client->Release();
    }
    const bool bt = bus.startsWith(QLatin1String("BTH"), Qt::CaseInsensitive);
    // One multi-argument arg(): a device name containing "%2" cannot capture a later value.
    return QStringLiteral("\"%1\" ch=%2 rate=%3 bus=%4 bt=%5")
        .arg(name.isEmpty() ? QStringLiteral("?") : name, QString::number(channels), QString::number(rate),
             bus.isEmpty() ? QStringLiteral("?") : bus, QString::number(bt ? 1 : 0));
}

const char *flowName(EDataFlow f) { return f == eRender ? "render" : f == eCapture ? "capture" : "all"; }
const char *roleName(ERole r) { return r == eConsole ? "console" : r == eMultimedia ? "multimedia" : "comms"; }

// The notification client. Windows calls it on a thread of its own; it only posts to
// the owner's thread, through a cell the owner closes in stop() before unregistering.
struct WatchCell {
    std::mutex mx;
    QObject *context = nullptr;   // guarded by mx; null once stopped
    std::atomic<bool> alive{true};
    std::function<void(const QString &)> onChange;   // set before registration, then read-only
};

class NotificationClient final : public IMMNotificationClient
{
public:
    explicit NotificationClient(std::shared_ptr<WatchCell> cell) : m_cell(std::move(cell)) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IMMNotificationClient))) {
            *ppv = static_cast<IMMNotificationClient *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
    {
        const QString what = QStringLiteral("%1/%2").arg(QLatin1String(flowName(flow)), QLatin1String(roleName(role)));
        std::lock_guard<std::mutex> lk(m_cell->mx);
        if (m_cell->context) {
            std::shared_ptr<WatchCell> cell = m_cell;
            QMetaObject::invokeMethod(m_cell->context, [cell, what]() {
                if (cell->alive.load()) cell->onChange(what);
            }, Qt::QueuedConnection);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    ~NotificationClient() = default;
    LONG m_ref = 1;
    std::shared_ptr<WatchCell> m_cell;
};

}  // namespace

QString describeDefaultAudioEndpoints()
{
    ComScope com(COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = createEnumerator();
    if (!en) return QStringLiteral("(no device enumerator)");
    QStringList parts;
    for (EDataFlow flow : { eCapture, eRender }) {
        QString consoleId;
        for (ERole role : { eConsole, eCommunications }) {
            const QString key = QStringLiteral("%1/%2").arg(QLatin1String(flowName(flow)), QLatin1String(roleName(role)));
            IMMDevice *dev = nullptr;
            if (FAILED(en->GetDefaultAudioEndpoint(flow, role, &dev)) || !dev) {
                parts << key + QStringLiteral("=none");
                continue;
            }
            const QString id = deviceId(dev);
            if (role == eConsole) consoleId = id;
            if (role == eCommunications && !id.isEmpty() && id == consoleId)
                parts << key + QStringLiteral("=(same as console)");
            else
                parts << key + QLatin1Char('=') + describeEndpoint(dev);
            dev->Release();
        }
    }
    en->Release();
    return parts.join(QStringLiteral("; "));
}

QString audioEndpointFriendlyName(const QByteArray &endpointId, bool render)
{
    ComScope com(COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = createEnumerator();
    if (!en) return {};
    IMMDevice *dev = nullptr;
    HRESULT hr;
    if (endpointId.isEmpty()) {
        hr = en->GetDefaultAudioEndpoint(render ? eRender : eCapture, eConsole, &dev);
    } else {
        const QString id = QString::fromUtf8(endpointId);
        hr = en->GetDevice(reinterpret_cast<LPCWSTR>(id.utf16()), &dev);
    }
    QString name;
    if (SUCCEEDED(hr) && dev) {
        name = friendlyName(dev);
        dev->Release();
    }
    en->Release();
    return name;
}

struct DefaultAudioDeviceWatch::Impl {
    HRESULT comHr = E_FAIL;
    IMMDeviceEnumerator *enumerator = nullptr;
    NotificationClient *client = nullptr;
    std::shared_ptr<WatchCell> cell;
};

DefaultAudioDeviceWatch::DefaultAudioDeviceWatch() = default;
DefaultAudioDeviceWatch::~DefaultAudioDeviceWatch() { stop(); }

bool DefaultAudioDeviceWatch::start(QObject *context, std::function<void(const QString &)> onChange)
{
    if (d || !context || !onChange) return false;
    auto impl = std::make_unique<Impl>();
    impl->comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    impl->enumerator = createEnumerator();
    if (impl->enumerator) {
        impl->cell = std::make_shared<WatchCell>();
        impl->cell->onChange = std::move(onChange);
        impl->cell->context = context;
        impl->client = new NotificationClient(impl->cell);
        if (SUCCEEDED(impl->enumerator->RegisterEndpointNotificationCallback(impl->client))) {
            d = std::move(impl);
            return true;
        }
        impl->client->Release();
        impl->enumerator->Release();
    }
    qWarning() << "[AUDDEV] default audio device watch unavailable (no device enumerator or registration failed)";
    if (SUCCEEDED(impl->comHr)) CoUninitialize();
    return false;
}

void DefaultAudioDeviceWatch::stop()
{
    if (!d) return;
    {
        std::lock_guard<std::mutex> lk(d->cell->mx);
        d->cell->context = nullptr;
        d->cell->alive.store(false);
    }
    d->enumerator->UnregisterEndpointNotificationCallback(d->client);
    d->client->Release();
    d->enumerator->Release();
    if (SUCCEEDED(d->comHr)) CoUninitialize();
    d.reset();
}

}  // namespace talq

#else  // not Windows

namespace talq {

QString describeDefaultAudioEndpoints() { return QStringLiteral("n/a"); }
QString audioEndpointFriendlyName(const QByteArray &, bool) { return {}; }

struct DefaultAudioDeviceWatch::Impl {};
DefaultAudioDeviceWatch::DefaultAudioDeviceWatch() = default;
DefaultAudioDeviceWatch::~DefaultAudioDeviceWatch() = default;
bool DefaultAudioDeviceWatch::start(QObject *, std::function<void(const QString &)>) { return false; }
void DefaultAudioDeviceWatch::stop() {}

}  // namespace talq

#endif
