#pragma once
// Instance profile. A side-by-side test build (-DTALQ_SIDE_BY_SIDE=ON, never shipped)
// runs next to an installed TalQ without touching it: own single-instance lock and
// pipe, HKCU remapped to HKCU\Software\TalQ-SideBySide\HKCU for this process, own
// Credential Manager targets, own AppData and log folders, and no updater (an
// installer would kill every talq.exe).

#include <QString>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace talq::profile {

#ifdef TALQ_SIDE_BY_SIDE
inline constexpr bool kSideBySide = true;
#else
inline constexpr bool kSideBySide = false;
#endif

inline QString singleInstanceLock()
{
    return kSideBySide ? QStringLiteral("TalQ_SideBySide_SingleInstance_Lock")
                       : QStringLiteral("TalQ_SingleInstance_Lock");
}

inline QString singleInstancePipe()
{
    return kSideBySide ? QStringLiteral("TalQ_SideBySide_SingleInstance_Pipe")
                       : QStringLiteral("TalQ_SingleInstance_Pipe");
}

// Prefix of every Windows Credential Manager target this build uses.
inline const wchar_t *credentialPrefix()
{
    return kSideBySide ? L"TalQ-SideBySide/" : L"TalQ/";
}

inline QString organizationName() { return kSideBySide ? QStringLiteral("TalQ-SideBySide") : QStringLiteral("TalQ"); }

// Side-by-side only: remaps HKCU for this process. Call first in main(); the sandbox persists.
inline bool enterSideBySideHive()
{
#if defined(TALQ_SIDE_BY_SIDE) && defined(Q_OS_WIN)
    HKEY hive = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TalQ-SideBySide\\HKCU", 0, nullptr, 0,
                        KEY_ALL_ACCESS, nullptr, &hive, nullptr) != ERROR_SUCCESS)
        return false;
    if (RegOverridePredefKey(HKEY_CURRENT_USER, hive) != ERROR_SUCCESS) {
        RegCloseKey(hive);
        return false;
    }
    return true;
#else
    return true;
#endif
}

} // namespace talq::profile
