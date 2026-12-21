#pragma once

// A window's title bar in the theme's colours: Windows 11 takes the colour, Windows 10 dark or light.

#include "painter/PainterTheme.h"

#include <QWidget>
#ifdef Q_OS_WIN
#include <windows.h>
#include <dwmapi.h>
#endif

namespace talq {

inline void tintTitleBar(QWidget *window, const PainterTheme &t)
{
#ifdef Q_OS_WIN
    const HWND hwnd = reinterpret_cast<HWND>(window->winId());
    const BOOL dark = t.theme != PainterTheme::Theme::Paper;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    const COLORREF ground = RGB(t.bgSidebar.red(), t.bgSidebar.green(), t.bgSidebar.blue());
    const COLORREF ink = RGB(t.textPrimary.red(), t.textPrimary.green(), t.textPrimary.blue());
    DwmSetWindowAttribute(hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &ground, sizeof(ground));
    DwmSetWindowAttribute(hwnd, 36 /*DWMWA_TEXT_COLOR*/, &ink, sizeof(ink));
#else
    Q_UNUSED(window); Q_UNUSED(t);
#endif
}

} // namespace talq
