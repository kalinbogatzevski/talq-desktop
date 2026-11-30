#pragma once

// An organisation's colour fitted to each theme, exactly as the Android app does:
// orgMix() truncates and orgReadableOn() searches both ways, unlike PainterTheme's.

#include <QColor>
#include <QString>
#include <QStringView>

#include <optional>

namespace talq::org {

// The tokens of one theme an organisation's colour is fitted against, as 0xRRGGBB.
struct OrgThemeGround {
    const char16_t *id;   // the desktop theme id == the Android one
    bool isLight;
    int bgPrimary, bgSecondary, bgSelected, bgMessageOwn, controlInk, textPrimary;
    int accent, accentSoft, mention, danger, amber;
};

// The four grounds (ember, warm, vivid, paper); nullptr for any other id.
const OrgThemeGround *orgThemeGround(QStringView desktopThemeId);
const OrgThemeGround *orgThemeGrounds(int *count);

// The accent-derived tokens of one theme for an organisation's colour.
struct OrgAccentSet {
    QColor accent;         // the fill: 3:1 on the ground, its ink 4.5:1 on it
    QColor accentText;     // as text: 4.5:1 on bgSelected
    QColor accentSoft;     // the calm tint
    QColor accentSoftInk;  // accent, readable on accentSoft
    QColor mention;
    QColor bgMessageOwn;   // the own bubble, kept readable under textPrimary
};

// The accent fitted to the theme, or nullopt when no lightness of it can do the
// accent's jobs there (the theme keeps its teal) or the input is invalid. Alpha ignored.
std::optional<OrgAccentSet> orgAccentSetFor(const QColor &accent, const QString &desktopThemeId);

// The fitted fill alone (OrgAccentSet::accent); an invalid QColor when
// orgAccentSetFor has none.
QColor orgAccentFor(const QColor &accent, const QString &desktopThemeId);

// The desktop theme id for a payload theme: ember/warm/vivid/paper as is, system
// -> "vivid" when dark, "paper" when light, anything else -> "".
QString desktopThemeIdFor(const QString &androidTheme, bool darkMode);

// The underlying helpers, for callers and org-check.
double orgContrastRatio(int a, int b);
int orgMix(int a, int b, double t);
int orgReadableOn(int c, int ground, double minRatio);

} // namespace talq::org
