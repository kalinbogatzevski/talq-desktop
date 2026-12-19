#pragma once

// Where GStreamer remembers what it found in our plugins. With that file a start takes 0.1 s of
// plugin checking, without it about 10 s. The default place is one file shared by every GStreamer
// program of this user, inside Windows' temporary internet files: Windows may clean it, another
// program writes its own plugins over ours, and then the next start scans everything again.

#include "core/InstanceProfile.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QString>

#ifdef Q_OS_WIN
#include <windows.h>
#include <stdlib.h>
#endif

namespace talq {

// One file per install folder: a second copy of TalQ has plugins of its own.
inline QString mediaRegistryFile(const QString &localAppData, const QString &installDir)
{
    const QByteArray id = QCryptographicHash::hash(QDir::cleanPath(installDir).toLower().toUtf8(),
                                                   QCryptographicHash::Sha1).toHex().left(10);
    return QDir::cleanPath(localAppData) + QLatin1Char('/') + profile::organizationName()
           + QStringLiteral("/media-registry-") + QString::fromLatin1(id) + QStringLiteral(".bin");
}

// Call before gst_init; the processes TalQ starts inherit it. Without a usable folder GStreamer
// keeps its default.
inline void useOwnMediaRegistry()
{
#ifdef Q_OS_WIN
    const QString base = qEnvironmentVariable("LOCALAPPDATA");
    wchar_t exe[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (base.isEmpty() || n == 0 || n >= MAX_PATH)
        return;
    const QString file = mediaRegistryFile(base, QFileInfo(QString::fromWCharArray(exe, int(n))).absolutePath());
    if (!QDir().mkpath(QFileInfo(file).absolutePath()))
        return;
    // Wide, so a user name in any script survives.
    _wputenv_s(L"GST_REGISTRY", reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(file).utf16()));
#endif
}

} // namespace talq
