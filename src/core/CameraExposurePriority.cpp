#include "CameraExposurePriority.h"

// See CameraExposurePriority.h for what this does and why.

#if defined(_WIN32)

#include <QDebug>
#include <QSettings>
#include <QStringList>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

// No INITGUID here: the Media Foundation attribute GUIDs come from libmfuuid and
// IID_IKsControl from libstrmiids. The one GUID they do not provide is defined
// below as a file-local constant.
#include <windows.h>
#include <objbase.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>

namespace {

// PROPSETID_VIDCAP_CAMERACONTROL
const GUID kCameraControlSet = {0xC6E13370, 0x30AC, 0x11d0, {0xa1, 0x8C, 0x00, 0xA0, 0xC9, 0x11, 0x89, 0x56}};
// KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY. MinGW's ksmedia.h enum stops at 18.
constexpr ULONG kAutoExposurePriority = 19;
constexpr ULONG kFlagsManual = 0x2;   // KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL
constexpr ULONG kTypeGet = 0x00000001;           // KSPROPERTY_TYPE_GET
constexpr ULONG kTypeSet = 0x00000002;           // KSPROPERTY_TYPE_SET
constexpr ULONG kTypeBasicSupport = 0x00000200;  // KSPROPERTY_TYPE_BASICSUPPORT

// KSPROPERTY and KSPROPERTY_CAMERACONTROL_S spelled out: MinGW's KSPROPERTY is a
// union with a LONGLONG member, and the driver wants the 8-byte-aligned 40-byte
// layout (a 36-byte request fails with ERROR_INSUFFICIENT_BUFFER, measured).
struct alignas(8) KsProp { GUID Set; ULONG Id; ULONG Flags; };
struct CamCtl { KsProp Prop; LONG Value; ULONG Flags; ULONG Caps; };
static_assert(sizeof(KsProp) == 24, "KSPROPERTY layout");
static_assert(sizeof(CamCtl) == 40, "KSPROPERTY_CAMERACONTROL_S layout");

const char *kJournalKey = "Video/aepRestore";

template <class T> void releaseCom(T *&p) { if (p) { p->Release(); p = nullptr; } }

// Media Foundation is loaded at run time, never imported: a load-time import of
// mf.dll / mfplat.dll would stop talq.exe from starting at all on a Windows
// edition without the Media Feature Pack (the "N" editions). Without them this
// feature just reports itself unsupported. (The GUIDs come from static libraries
// and need no DLL.)
struct MfApi
{
    HRESULT (WINAPI *startup)(ULONG, DWORD) = nullptr;
    HRESULT (WINAPI *shutdown)() = nullptr;
    HRESULT (WINAPI *createAttributes)(IMFAttributes **, UINT32) = nullptr;
    HRESULT (WINAPI *enumDeviceSources)(IMFAttributes *, IMFActivate ***, UINT32 *) = nullptr;
    bool ok() const { return startup && shutdown && createAttributes && enumDeviceSources; }
};
MfApi g_mf;   // worker thread only

template <class F> void loadProc(HMODULE dll, const char *name, F &out)
{
    out = dll ? reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(dll, name))) : nullptr;
}

bool loadMf()
{
    HMODULE plat = LoadLibraryW(L"mfplat.dll");
    HMODULE mf = LoadLibraryW(L"mf.dll");
    loadProc(plat, "MFStartup", g_mf.startup);
    loadProc(plat, "MFShutdown", g_mf.shutdown);
    loadProc(plat, "MFCreateAttributes", g_mf.createAttributes);
    loadProc(mf, "MFEnumDeviceSources", g_mf.enumDeviceSources);
    return g_mf.ok();   // the modules stay loaded for the life of the process
}

QString hrText(HRESULT hr) { return QStringLiteral("0x%1").arg(quint32(hr), 8, 16, QLatin1Char('0')); }

// ---- the camera, opened for one operation ----------------------------------

struct Camera
{
    QString link;       // normalised (CameraExposurePriority::normaliseLink)
    QString rawLink;
    QString name;
    QString matchedBy;  // "link", "name", "only camera"
    IMFMediaSource *source = nullptr;
    IKsControl *ks = nullptr;

    // The IMFMediaSource is held only for the length of one operation, never for
    // the whole call: the camera keeps the value after its last client lets go
    // (measured on the integrated camera this was built on: set from a second
    // process, that process exits, the value stays), so there is nothing to gain
    // from holding a second client on the device while TalQ's own capture runs.
    ~Camera()
    {
        releaseCom(ks);
        if (source) { source->Shutdown(); releaseCom(source); }
    }
};

QString allocatedString(IMFActivate *a, const GUID &key)
{
    WCHAR *w = nullptr;
    UINT32 len = 0;
    if (FAILED(a->GetAllocatedString(key, &w, &len)) || !w) return {};
    const QString s = QString::fromWCharArray(w, int(len));
    CoTaskMemFree(w);
    return s;
}

// Finds the camera in Media Foundation's device list and opens it. With
// byLinkOnly the identity must be a link (journal restores); otherwise the
// order is link, then friendly name, then "the only camera there is".
std::unique_ptr<Camera> openCamera(const QString &deviceId, const QString &deviceName,
                                   bool byLinkOnly, QString *whyNot)
{
    IMFAttributes *attr = nullptr;
    HRESULT hr = g_mf.createAttributes(&attr, 1);
    if (SUCCEEDED(hr))
        hr = attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate **devs = nullptr;
    UINT32 count = 0;
    if (SUCCEEDED(hr)) hr = g_mf.enumDeviceSources(attr, &devs, &count);
    releaseCom(attr);
    if (FAILED(hr)) { *whyNot = QStringLiteral("camera list unavailable (%1)").arg(hrText(hr)); return nullptr; }

    const QString wantLink = CameraExposurePriority::normaliseLink(deviceId);
    int pick = -1;
    QString how;
    QStringList links, names;
    for (UINT32 i = 0; i < count; ++i) {
        links << allocatedString(devs[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK);
        names << allocatedString(devs[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
    }
    if (!wantLink.isEmpty()) {
        for (int i = 0; i < links.size() && pick < 0; ++i)
            if (CameraExposurePriority::normaliseLink(links[i]) == wantLink) { pick = i; how = QStringLiteral("link"); }
    }
    if (pick < 0 && !byLinkOnly && !deviceName.isEmpty()) {
        for (int i = 0; i < names.size() && pick < 0; ++i)
            if (names[i].compare(deviceName, Qt::CaseInsensitive) == 0) { pick = i; how = QStringLiteral("name"); }
    }
    if (pick < 0 && !byLinkOnly && count == 1) { pick = 0; how = QStringLiteral("only camera"); }

    std::unique_ptr<Camera> cam;
    if (pick < 0) {
        *whyNot = count == 0 ? QStringLiteral("no camera listed")
                             : QStringLiteral("camera not found among %1 (wanted id '%2', name '%3')")
                                   .arg(count).arg(deviceId, deviceName);
    } else {
        cam = std::make_unique<Camera>();
        cam->rawLink = links[pick];
        cam->link = CameraExposurePriority::normaliseLink(links[pick]);
        cam->name = names[pick];
        cam->matchedBy = how;
        hr = devs[pick]->ActivateObject(IID_PPV_ARGS(&cam->source));
        if (FAILED(hr)) {
            *whyNot = QStringLiteral("could not open '%1' (%2)").arg(cam->name, hrText(hr));
            cam.reset();
        } else {
            hr = cam->source->QueryInterface(IID_IKsControl, reinterpret_cast<void **>(&cam->ks));
            if (FAILED(hr) || !cam->ks) {
                *whyNot = QStringLiteral("'%1' offers no camera controls (%2)").arg(cam->name, hrText(hr));
                cam.reset();
            }
        }
    }
    for (UINT32 i = 0; i < count; ++i) devs[i]->Release();
    CoTaskMemFree(devs);
    return cam;
}

bool getAep(IKsControl *ks, LONG *value, QString *whyNot)
{
    CamCtl c{};
    c.Prop.Set = kCameraControlSet;
    c.Prop.Id = kAutoExposurePriority;
    c.Prop.Flags = kTypeGet;
    ULONG ret = 0;
    const HRESULT hr = ks->KsProperty(reinterpret_cast<PKSPROPERTY>(&c), sizeof(c), &c, sizeof(c), &ret);
    if (FAILED(hr)) { *whyNot = QStringLiteral("read failed (%1)").arg(hrText(hr)); return false; }
    *value = c.Value;
    return true;
}

bool setAep(IKsControl *ks, LONG value, QString *whyNot)
{
    CamCtl c{};
    c.Prop.Set = kCameraControlSet;
    c.Prop.Id = kAutoExposurePriority;
    c.Prop.Flags = kTypeSet;
    c.Value = value;
    c.Flags = kFlagsManual;
    ULONG ret = 0;
    const HRESULT hr = ks->KsProperty(reinterpret_cast<PKSPROPERTY>(&c), sizeof(c), &c, sizeof(c), &ret);
    if (FAILED(hr)) { *whyNot = QStringLiteral("write failed (%1)").arg(hrText(hr)); return false; }
    return true;
}

// KSPROPERTY_TYPE_BASICSUPPORT: the camera must allow SET and accept 0.
// Answer layout (measured, 72 bytes): KSPROPERTY_DESCRIPTION (40: AccessFlags,
// DescriptionSize, PropTypeSet, MembersListCount, Reserved), then one
// KSPROPERTY_MEMBERSHEADER (16: MembersFlags, MembersSize, MembersCount, Flags),
// then the members: KSPROPERTY_STEPPING_LONG (16: delta, reserved, min, max) for
// a range, or bare LONGs for a value list.
bool supportsOff(IKsControl *ks, QString *whyNot)
{
    alignas(8) unsigned char buf[512];
    std::memset(buf, 0, sizeof buf);
    KsProp p{};
    p.Set = kCameraControlSet;
    p.Id = kAutoExposurePriority;
    p.Flags = kTypeBasicSupport;
    ULONG ret = 0;
    const HRESULT hr = ks->KsProperty(reinterpret_cast<PKSPROPERTY>(&p), sizeof(p), buf, sizeof buf, &ret);
    if (FAILED(hr)) { *whyNot = QStringLiteral("control not offered (%1)").arg(hrText(hr)); return false; }
    auto u32 = [&](size_t off) { quint32 v = 0; std::memcpy(&v, buf + off, 4); return v; };
    auto i32 = [&](size_t off) { qint32 v = 0; std::memcpy(&v, buf + off, 4); return v; };
    if (ret < 4) { *whyNot = QStringLiteral("empty capability answer"); return false; }
    const quint32 access = u32(0);
    if (!(access & kTypeSet)) { *whyNot = QStringLiteral("control is read-only (access 0x%1)").arg(access, 0, 16); return false; }
    if (ret < 40 + 16) { *whyNot = QStringLiteral("camera reports no value range"); return false; }
    const quint32 membersFlags = u32(40), membersSize = u32(44), membersCount = u32(48);
    size_t off = 56;
    for (quint32 i = 0; i < membersCount && off + membersSize <= ret && membersSize > 0; ++i, off += membersSize) {
        if ((membersFlags == 1 /*RANGES*/ || membersFlags == 3 /*STEPPEDRANGES*/) && membersSize >= 16) {
            if (i32(off + 8) <= 0 && i32(off + 12) >= 0) return true;
        } else if ((membersFlags == 1 || membersFlags == 3) && membersSize == 8) {   // KSPROPERTY_BOUNDS_LONG
            if (i32(off) <= 0 && i32(off + 4) >= 0) return true;
        } else if (membersFlags == 2 /*VALUES*/ && membersSize >= 4) {
            if (i32(off) == 0) return true;
        }
    }
    *whyNot = QStringLiteral("0 is not an allowed value (members 0x%1, %2 of %3 bytes)")
                  .arg(membersFlags, 0, 16).arg(membersCount).arg(membersSize);
    return false;
}

// ---- journal ----------------------------------------------------------------

bool writeJournal(const QString &link, LONG oldValue)
{
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    s.setValue(QLatin1String(kJournalKey), QStringLiteral("%1|%2").arg(link).arg(oldValue));
    s.sync();   // on the worker thread, and it must be on disk BEFORE the camera changes
    return s.status() == QSettings::NoError;
}

void clearJournal()
{
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    s.remove(QLatin1String(kJournalKey));
    s.sync();
}

bool parseJournal(const QString &entry, QString *link, LONG *oldValue)
{
    const int bar = entry.lastIndexOf(QLatin1Char('|'));
    if (bar <= 0) return false;
    bool ok = false;
    const long v = entry.mid(bar + 1).toLong(&ok);
    if (!ok) return false;
    *link = entry.left(bar);
    *oldValue = LONG(v);
    return true;
}

// ---- the worker -------------------------------------------------------------

enum class Op { Recover, Apply, Restore };

struct Request
{
    Op op;
    QString id;      // Apply: MediaDevice id; Recover: the journal entry
    QString name;
    QString why;
};

struct Held   // worker thread only: what TalQ has changed and not yet put back
{
    bool active = false;
    bool changedByUs = false;   // false: the camera already read 0, nothing to put back
    QString link;
    QString name;
    LONG oldValue = 1;
};

struct State
{
    std::mutex m;
    std::condition_variable cv;
    std::deque<Request> queue;
    bool started = false;
    bool closed = false;    // shutdown() was called: take no more requests
    bool exited = false;
    const void *owner = nullptr;   // GUI side: whose apply is current
    Held held;                     // worker side
};

// Never destroyed: a worker that shutdown() had to leave running (a driver call
// not returning) may still touch it while the process exits.
State &state()
{
    static State *s = new State;
    return *s;
}

void logLine(const QString &s) { qInfo().noquote() << "[CAMEXP]" << s; }

void doRestore(State &st, const QString &why)
{
    Held h = st.held;
    if (!h.active) return;
    st.held = Held{};
    if (!h.changedByUs) {
        logLine(QStringLiteral("restore skipped: '%1' was already off before TalQ, left as it is (%2)").arg(h.name, why));
        return;
    }
    QString err;
    std::unique_ptr<Camera> cam = openCamera(h.link, QString(), true, &err);
    if (!cam) {
        // Left in the journal: the next start tries again.
        logLine(QStringLiteral("restore skipped: %1; kept in the journal for the next start (%2)").arg(err, why));
        return;
    }
    LONG now = -1;
    if (!getAep(cam->ks, &now, &err)) {
        logLine(QStringLiteral("restore skipped: '%1' %2; kept in the journal for the next start (%3)").arg(cam->name, err, why));
        return;
    }
    if (now != 0) {
        logLine(QStringLiteral("restore skipped: '%1' now reads %2, changed by something else, left as it is (%3)")
                    .arg(cam->name).arg(now).arg(why));
        clearJournal();
        return;
    }
    if (!setAep(cam->ks, h.oldValue, &err)) {
        logLine(QStringLiteral("restore failed: '%1' %2; kept in the journal for the next start (%3)").arg(cam->name, err, why));
        return;
    }
    LONG back = -1;
    getAep(cam->ks, &back, &err);
    clearJournal();
    logLine(QStringLiteral("restored: auto-exposure priority back to %1 on '%2' (reads %3; %4)")
                .arg(h.oldValue).arg(cam->name).arg(back).arg(why));
}

void doApply(State &st, const Request &r)
{
    QString err;
    std::unique_ptr<Camera> cam = openCamera(r.id, r.name, false, &err);
    if (!cam) { logLine(QStringLiteral("skipped: %1 (%2)").arg(err, r.why)); return; }

    if (st.held.active && st.held.link != cam->link) {
        // Another camera is still held (a switch whose restore did not come
        // first): put that one back before touching this one.
        cam.reset();
        doRestore(st, QStringLiteral("camera changed"));
        cam = openCamera(r.id, r.name, false, &err);
        if (!cam) { logLine(QStringLiteral("skipped: %1 (%2)").arg(err, r.why)); return; }
    }

    const QString ident = QStringLiteral("'%1' (matched by %2, id '%3', link '%4')")
                              .arg(cam->name, cam->matchedBy, r.id, cam->rawLink);

    if (st.held.active) {   // same camera, already ours: the source restarted, or a re-apply
        if (!st.held.changedByUs) return;   // it read 0 before TalQ; nothing of ours to keep up
        LONG now = -1;
        if (!getAep(cam->ks, &now, &err)) { logLine(QStringLiteral("skipped: %1 %2 (%3)").arg(ident, err, r.why)); return; }
        if (now == 0) return;               // still off; the journal still holds the original value
        if (!setAep(cam->ks, 0, &err)) { logLine(QStringLiteral("skipped: %1 %2 (%3)").arg(ident, err, r.why)); return; }
        logLine(QStringLiteral("applied again: %1 had gone back to %2 (%3)").arg(ident).arg(now).arg(r.why));
        return;
    }

    if (!supportsOff(cam->ks, &err)) { logLine(QStringLiteral("unsupported: %1 %2 (%3)").arg(ident, err, r.why)); return; }
    LONG old = -1;
    if (!getAep(cam->ks, &old, &err)) { logLine(QStringLiteral("unsupported: %1 %2 (%3)").arg(ident, err, r.why)); return; }
    if (old == 0) {
        // Off already. If OUR journal names this camera, a restore of this session
        // failed (or could not open it) and the 0 is ours: keep the journalled
        // value so the next restore still puts it back.
        QString jLink;
        LONG jOld = 1;
        const QString entry = QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ"))
                                  .value(QLatin1String(kJournalKey)).toString();
        if (parseJournal(entry, &jLink, &jOld) && jLink == cam->link && jOld != 0) {
            st.held = Held{true, true, cam->link, cam->name, jOld};
            logLine(QStringLiteral("applied: %1 still off from earlier in this session; journal kept (%2)").arg(ident, r.why));
            return;
        }
        st.held = Held{true, false, cam->link, cam->name, 0};
        logLine(QStringLiteral("skipped: %1 already has auto-exposure priority off (%2)").arg(ident, r.why));
        return;
    }
    if (!writeJournal(cam->link, old)) {
        logLine(QStringLiteral("skipped: could not write the restore journal, camera not touched (%1)").arg(r.why));
        return;
    }
    if (!setAep(cam->ks, 0, &err)) {
        clearJournal();
        logLine(QStringLiteral("unsupported: %1 %2 (%3)").arg(ident, err, r.why));
        return;
    }
    LONG now = -1;
    if (!getAep(cam->ks, &now, &err) || now != 0) {
        // The write was accepted but did not take. Nothing of ours to undo.
        clearJournal();
        logLine(QStringLiteral("unsupported: %1 accepted the change but reads %2 (%3)").arg(ident).arg(now).arg(r.why));
        return;
    }
    st.held = Held{true, true, cam->link, cam->name, old};
    logLine(QStringLiteral("applied: auto-exposure priority %1 -> 0 on %2 (%3)").arg(old).arg(ident, r.why));
}

void doRecover(const QString &entry)
{
    QString link, err;
    LONG old = 1;
    if (!parseJournal(entry, &link, &old)) {
        clearJournal();
        logLine(QStringLiteral("journal unreadable ('%1'), dropped").arg(entry));
        return;
    }
    std::unique_ptr<Camera> cam = openCamera(link, QString(), true, &err);
    if (!cam) {
        // Dropped, as specified: the camera is not here to read. A USB camera
        // normally starts from its defaults when it is plugged in again.
        clearJournal();
        logLine(QStringLiteral("start-up restore skipped: %1; journal dropped").arg(err));
        return;
    }
    LONG now = -1;
    if (!getAep(cam->ks, &now, &err)) {
        clearJournal();
        logLine(QStringLiteral("start-up restore skipped: '%1' %2; journal dropped").arg(cam->name, err));
        return;
    }
    if (now != 0) {
        clearJournal();
        logLine(QStringLiteral("start-up restore skipped: '%1' already reads %2").arg(cam->name).arg(now));
        return;
    }
    if (!setAep(cam->ks, old, &err)) {
        clearJournal();
        logLine(QStringLiteral("start-up restore failed: '%1' %2; journal dropped").arg(cam->name, err));
        return;
    }
    clearJournal();
    logLine(QStringLiteral("restored at start-up: auto-exposure priority back to %1 on '%2' (left off by a session that did not end cleanly)")
                .arg(old).arg(cam->name));
}

void workerMain()
{
    State &st = state();
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const HRESULT mf = loadMf() ? g_mf.startup(MF_VERSION, MFSTARTUP_FULL) : HRESULT(E_NOTIMPL);
    if (FAILED(mf)) logLine(QStringLiteral("unsupported: Media Foundation unavailable (%1); no camera will be changed").arg(hrText(mf)));
    for (;;) {
        Request r;
        {
            std::unique_lock<std::mutex> lk(st.m);
            st.cv.wait(lk, [&] { return !st.queue.empty() || st.closed; });
            if (st.queue.empty()) break;   // closed, and everything queued is done
            r = st.queue.front();
            st.queue.pop_front();
        }
        if (FAILED(mf)) continue;
        switch (r.op) {
        case Op::Recover: doRecover(r.id); break;
        case Op::Apply:   doApply(st, r); break;
        case Op::Restore: doRestore(st, r.why); break;
        }
    }
    if (SUCCEEDED(mf)) g_mf.shutdown();
    if (SUCCEEDED(co)) CoUninitialize();
    std::lock_guard<std::mutex> lk(st.m);
    st.exited = true;
    st.cv.notify_all();
}

// Caller holds st.m.
void enqueueLocked(State &st, Request r)
{
    st.queue.push_back(std::move(r));
    if (!st.started) {
        st.started = true;
        std::thread(workerMain).detach();   // shutdown() waits on `exited`, never joins
    }
    st.cv.notify_all();
}

} // namespace

void CameraExposurePriority::recoverAtStartup()
{
    const QString entry = QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ"))
                              .value(QLatin1String(kJournalKey)).toString();
    if (entry.isEmpty()) return;
    State &st = state();
    std::lock_guard<std::mutex> lk(st.m);
    if (st.closed) return;
    enqueueLocked(st, Request{Op::Recover, entry, QString(), QStringLiteral("start-up")});
}

void CameraExposurePriority::apply(const void *owner, const QString &deviceId, const QString &deviceName,
                                   const char *why)
{
    if (!owner) return;
    State &st = state();
    std::lock_guard<std::mutex> lk(st.m);
    if (st.closed) return;
    st.owner = owner;
    enqueueLocked(st, Request{Op::Apply, deviceId, deviceName, QString::fromLatin1(why)});
}

void CameraExposurePriority::release(const void *owner, const char *why)
{
    if (!owner) return;
    State &st = state();
    std::lock_guard<std::mutex> lk(st.m);
    if (st.closed || st.owner != owner) return;
    st.owner = nullptr;
    enqueueLocked(st, Request{Op::Restore, QString(), QString(), QString::fromLatin1(why)});
}

void CameraExposurePriority::shutdown(int timeoutMs)
{
    State &st = state();
    std::unique_lock<std::mutex> lk(st.m);
    if (st.closed) return;
    st.owner = nullptr;
    if (!st.started) { st.closed = true; return; }
    // The worker drains the queue (a pending apply included) and then this
    // restore, then exits.
    st.queue.push_back(Request{Op::Restore, QString(), QString(), QStringLiteral("quit")});
    st.closed = true;
    st.cv.notify_all();
    if (!st.cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return st.exited; }))
        qWarning().noquote() << "[CAMEXP] restore at quit did not finish within" << timeoutMs
                             << "ms; the journal stays and the next start restores the camera";
}

#else   // not Windows: nothing to do

void CameraExposurePriority::recoverAtStartup() {}
void CameraExposurePriority::apply(const void *, const QString &, const QString &, const char *) {}
void CameraExposurePriority::release(const void *, const char *) {}
void CameraExposurePriority::shutdown(int) {}

#endif
