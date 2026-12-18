#pragma once

#include <QString>
#include <QVariant>

// What clicking X on the main window does. Picked in Settings > General > Behavior.
//
//   MinimizeToTaskbar  the window is minimized: it keeps its taskbar button, so the
//                      unread count stays visible on it (the default).
//   MinimizeToTray     the window is hidden: no taskbar button, not in Alt+Tab; only
//                      the tray icon (with its unread count) remains.
//   Quit               TalQ closes.
//
// Stored under General/closeToTray, the key of the older on/off setting. That one held
// a bool (true = minimize to the taskbar, false = quit) and is still read as such, so
// nobody's behaviour changes and nothing needs converting.
namespace CloseBehavior {

enum class Mode { MinimizeToTaskbar, MinimizeToTray, Quit };

// Inside the "General" settings group.
inline QString settingsKey() { return QStringLiteral("closeToTray"); }

inline QString id(Mode m)
{
    switch (m) {
    case Mode::MinimizeToTray: return QStringLiteral("tray");
    case Mode::Quit:           return QStringLiteral("quit");
    case Mode::MinimizeToTaskbar: break;
    }
    return QStringLiteral("minimize");
}

// A stored value: one of the ids above, or the old bool ("true"/"false"). Anything
// else, or nothing stored, gives the default.
inline Mode fromStored(const QVariant &v)
{
    const QString s = v.toString().trimmed().toLower();
    if (s == QLatin1String("tray"))
        return Mode::MinimizeToTray;
    if (s == QLatin1String("quit") || s == QLatin1String("false") || s == QLatin1String("0"))
        return Mode::Quit;
    return Mode::MinimizeToTaskbar;
}

}  // namespace CloseBehavior
