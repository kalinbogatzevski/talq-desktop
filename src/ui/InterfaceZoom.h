#pragma once
// Interface zoom: the whole window larger or smaller (text, icons, cards,
// dialogs), live, from Ctrl+= / Ctrl+- / Ctrl+0 or Settings > Appearance.
//
// Qt has no public call for this. Its high-DPI scale is normally fixed when the
// application starts (QT_SCALE_FACTOR). This uses the same machinery at run
// time, through Qt's private API:
//   1. QHighDpiScaling::setGlobalFactor(f): the factor every window maps its
//      logical size to device pixels with (Qt logs a warning that it should be
//      called before windows exist; the two steps below are what makes it safe).
//   2. Each window is told its device pixel ratio changed, so it repaints with
//      the new ratio.
//   3. Each window is handed its own native geometry again, so Qt works its
//      logical size out anew: the window stays the same size on screen and its
//      contents are laid out larger or smaller inside it.
// Checked 2026-12-11 with Qt 6.10.1 on Windows: at 1.5 a 300x150 window became
// 200x100 logical at ratio 3.0 in the same 600x300 native client, re-laid out
// and sharp; back at 1.0 it was exactly as before.
//
// The chosen step is kept under Theme/interfaceScale and applied at start,
// before any window exists.

#include <QGuiApplication>
#include <QSettings>
#include <QWindow>
#include <QtGui/private/qhighdpiscaling_p.h>
#include <qpa/qplatformwindow.h>
#include <qpa/qwindowsysteminterface.h>
#include <cmath>

namespace talq::zoom {

// The steps Ctrl+= and Ctrl+- move through, and the Settings list.
inline constexpr double kSteps[] = {0.8, 0.9, 1.0, 1.1, 1.25, 1.5, 1.75, 2.0};
inline constexpr int kStepCount = int(sizeof(kSteps) / sizeof(kSteps[0]));

inline int nearestStep(double z)
{
    int best = 2;   // 1.0
    for (int i = 0; i < kStepCount; ++i)
        if (std::fabs(kSteps[i] - z) < std::fabs(kSteps[best] - z))
            best = i;
    return best;
}

inline double stored()
{
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    return kSteps[nearestStep(s.value(QStringLiteral("Theme/interfaceScale"), 1.0).toDouble())];
}

inline void store(double z)
{
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    s.setValue(QStringLiteral("Theme/interfaceScale"), z);
}

// One step up (+1) or down (-1) from z, held at the ends.
inline double step(double z, int dir)
{
    const int i = nearestStep(z) + (dir > 0 ? 1 : -1);
    return kSteps[i < 0 ? 0 : (i >= kStepCount ? kStepCount - 1 : i)];
}

// Applies z to every window now. A QT_SCALE_FACTOR the user set themselves wins.
inline void apply(double z)
{
    if (qEnvironmentVariableIsSet("QT_SCALE_FACTOR"))
        return;
    QHighDpiScaling::setGlobalFactor(z);
    const auto windows = QGuiApplication::allWindows();
    for (QWindow *w : windows) {
        if (!w->handle())
            continue;
        QWindowSystemInterface::handleWindowDevicePixelRatioChanged(w);
        QWindowSystemInterface::handleGeometryChange(w, w->handle()->geometry());
    }
    QWindowSystemInterface::flushWindowSystemEvents();
}

} // namespace talq::zoom
