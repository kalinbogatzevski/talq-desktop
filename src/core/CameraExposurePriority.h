#pragma once

#include <QString>

// "Keep full frame rate in dim light" (Settings > Camera).
//
// What it does: while TalQ's camera is on in a call, it turns OFF the camera's
// UVC control "auto-exposure priority" and puts the old value back afterwards.
// With that control ON (the usual default), a webcam in a dim room may lengthen
// each frame's exposure to brighten the picture, which LOWERS its frame rate:
// measured on a laptop's integrated USB camera on an evening, 1280x720 ran at
// about 8 fps with it on and 18.5-19.6 fps with it off. The cost is a darker
// picture, which is why it is an option and off by default.
//
// How: Media Foundation's device list (the same one mfvideosrc opens), the
// device's IKsControl, and property 19 of PROPSETID_VIDCAP_CAMERACONTROL
// (KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY). The write works from a
// second client while mfvideosrc is streaming, so nothing in the pipeline has
// to change.
//
// The value STAYS in the camera after the client that set it has let go (and
// so after TalQ exits or crashes). Therefore:
//  - every change is written to a restore journal (QSettings TalQ/TalQ,
//    Video/aepRestore = "<camera link>|<old value>") BEFORE the camera is
//    touched, and cleared once the old value is back;
//  - recoverAtStartup() puts back a value a crashed session left behind;
//  - shutdown() (on aboutToQuit) restores synchronously, waiting at most the
//    given time.
//
// Threading: every call here is cheap and never blocks the caller (except
// shutdown(), bounded). The COM / Media Foundation work runs on one worker
// thread, started on first use, that takes requests one at a time in the order
// they were made, so an apply and a restore can never overlap and a restore
// always follows the apply it undoes.
//
// Ownership: apply() names an owner (the pipeline whose camera is running).
// release() by that owner restores; release() by anyone else does nothing, so a
// pipeline that is being torn down cannot undo the setting for the one that
// replaced it. Safe to call release() from teardown paths repeatedly.
//
// Windows only: elsewhere every function is a no-op.
class CameraExposurePriority
{
public:
    // A camera's identity in a form comparable across the two Windows capture
    // providers. Media Foundation's symbolic link and a KS / DirectShow device
    // path differ only in the trailing interface class ("#{guid}\global"), and
    // in case, so: lower-case it and cut from the last "#{" on.
    //   \\?\usb#vid_1234&pid_abcd&mi_00#7&1a2b3c4&0&0000#{e5323777-...}\global
    //   -> \\?\usb#vid_1234&pid_abcd&mi_00#7&1a2b3c4&0&0000
    static QString normaliseLink(const QString &link)
    {
        QString s = link.trimmed().toLower();
        const int cut = s.lastIndexOf(QLatin1String("#{"));
        if (cut > 0) s.truncate(cut);
        return s;
    }

    // Main thread, early in main(): if a restore journal is left over from a
    // session that did not end cleanly, queue its restore. Reads the journal on
    // the caller's thread (one settings read); starts the worker only if there is
    // one, so it costs nothing on a normal start.
    static void recoverAtStartup();

    // The owner's camera is delivering frames: turn auto-exposure priority off on
    // the camera identified by deviceId (MediaDevice::id: a device path when the
    // provider gave one) or deviceName (its friendly name). `why` goes into the log.
    static void apply(const void *owner, const QString &deviceId, const QString &deviceName,
                      const char *why);

    // The owner's camera stopped, or the option was turned off: put the old value
    // back. A no-op unless `owner` is the one that applied.
    static void release(const void *owner, const char *why);

    // aboutToQuit: restore whatever is applied, then stop the worker, waiting at
    // most timeoutMs. Later apply()/release() calls are ignored. If the wait runs
    // out (a camera driver call not returning), the journal stays and the next
    // start restores it.
    static void shutdown(int timeoutMs);
};
