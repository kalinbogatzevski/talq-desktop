#include "core/org/OrgColors.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace talq::org {

namespace {

// KEEP IN STEP with PainterTheme.cpp (org-check compares them); accentSoft on Warm
// and Vivid keeps the Android app's value so fitted colours match the phone's.
const OrgThemeGround kGrounds[] = {
    {u"ember", false, 0x221C16, 0x281F18, 0x382C1F, 0x18312D, 0x0E1817, 0xF6F1E8, 0x1AC2AF, 0x253C33, 0x14B8A6, 0xEC8A64, 0xF3A948},
    {u"warm",  false, 0x241D15, 0x2C2318, 0x3F311E, 0x17332D, 0x0E1817, 0xF7F1E6, 0x1ECDB6, 0x294134, 0x14B8A6, 0xF08A62, 0xF6AD3E},
    {u"vivid", false, 0x271D12, 0x312517, 0x46341D, 0x133630, 0x06201C, 0xFCF5E7, 0x21E3C8, 0x2E473A, 0x14B8A6, 0xFF9163, 0xFFB84A},
    {u"paper", true,  0xFBF6ED, 0xEFE8D8, 0xE9E0CD, 0xD7ECE6, 0xFFFDF5, 0x1A1613, 0x0D9488, 0xC6D9CA, 0x0C6A5F, 0x9E462D, 0x855615},
};

int red(int c) { return (c >> 16) & 0xFF; }
int green(int c) { return (c >> 8) & 0xFF; }
int blue(int c) { return c & 0xFF; }
int clampChannel(int v) { return std::clamp(v, 0, 255); }

double luminance(int c)
{
    auto channel = [](int v) {
        const double s = v / 255.0;
        return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * channel(red(c)) + 0.7152 * channel(green(c)) + 0.0722 * channel(blue(c));
}

struct Hsl {
    double h, s, l;
};

Hsl hsl(int c)
{
    const double r = red(c) / 255.0;
    const double g = green(c) / 255.0;
    const double b = blue(c) / 255.0;
    const double mx = std::max(r, std::max(g, b));
    const double mn = std::min(r, std::min(g, b));
    const double l = (mx + mn) / 2;
    if (mx == mn)
        return {0.0, 0.0, l};
    const double d = mx - mn;
    const double s = l > 0.5 ? d / (2 - mx - mn) : d / (mx + mn);
    double h;
    if (mx == r)
        h = ((g - b) / d + (g < b ? 6 : 0)) / 6;
    else if (mx == g)
        h = ((b - r) / d + 2) / 6;
    else
        h = ((r - g) / d + 4) / 6;
    return {h, s, l};
}

// (x * 255 + 0.5) truncated toward zero, then clamped, as on Android.
int toChannel(double v) { return clampChannel(static_cast<int>(v * 255 + 0.5)); }

int withLightness(int c, double l)
{
    const Hsl x = hsl(c);
    const double h = x.h;
    const double s = x.s;
    if (s == 0.0) {
        const int v = toChannel(l);
        return (v << 16) | (v << 8) | v;
    }
    const double q = l < 0.5 ? l * (1 + s) : l + s - l * s;
    const double p = 2 * l - q;
    auto hue = [p, q](double t) {
        if (t < 0)
            t += 1.0;
        if (t > 1)
            t -= 1.0;
        double v;
        if (t < 1.0 / 6)
            v = p + (q - p) * 6 * t;
        else if (t < 1.0 / 2)
            v = q;
        else if (t < 2.0 / 3)
            v = p + (q - p) * (2.0 / 3 - t) * 6;
        else
            v = p;
        return toChannel(v);
    };
    return (hue(h + 1.0 / 3) << 16) | (hue(h) << 8) | hue(h - 1.0 / 3);
}

// The colour nearest to c in lightness (same hue and saturation) that passes,
// trying darker before lighter at each step.
std::optional<int> moveLightness(int c, const std::function<bool(int)> &passes)
{
    if (passes(c))
        return c;
    const double l = hsl(c).l;
    for (int i = 1; i <= 200; ++i) {
        const double step = i / 200.0;
        for (double nl : {l - step, l + step}) {
            if (nl < 0.0 || nl > 1.0)
                continue;
            const int cand = withLightness(c, nl);
            if (passes(cand))
                return cand;
        }
    }
    return std::nullopt;
}

// How far along base -> accent the theme's own colour sits.
double fitT(int base, int accent, int own)
{
    double num = 0.0;
    double den = 0.0;
    for (int shift : {16, 8, 0}) {
        const double b = (base >> shift) & 0xFF;
        const double a = (accent >> shift) & 0xFF;
        const double o = (own >> shift) & 0xFF;
        num += (o - b) * (a - b);
        den += (a - b) * (a - b);
    }
    return den == 0.0 ? 0.0 : std::clamp(num / den, 0.0, 1.0);
}

QColor rgbColor(int c) { return QColor::fromRgb(QRgb(0xFF000000u | quint32(c & 0xFFFFFF))); }

} // namespace

double orgContrastRatio(int a, int b)
{
    const double la = luminance(a);
    const double lb = luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

int orgMix(int a, int b, double t)   // truncates, unlike mixColor
{
    auto ch = [a, b, t](int shift) {
        const int x = (a >> shift) & 0xFF;
        const int y = (b >> shift) & 0xFF;
        return clampChannel(static_cast<int>(x + (y - x) * t));
    };
    return (ch(16) << 16) | (ch(8) << 8) | ch(0);
}

int orgReadableOn(int c, int ground, double minRatio)
{
    if (const auto moved = moveLightness(c, [&](int x) { return orgContrastRatio(x, ground) >= minRatio; }))
        return *moved;
    int best = c;
    double bestRatio = orgContrastRatio(c, ground);
    for (int i = 1; i <= 200; ++i) {
        for (double l : {hsl(c).l - i / 200.0, hsl(c).l + i / 200.0}) {
            if (l < 0.0 || l > 1.0)
                continue;
            const int cand = withLightness(c, l);
            const double r = orgContrastRatio(cand, ground);
            if (r > bestRatio) {
                bestRatio = r;
                best = cand;
            }
        }
    }
    return best;
}

const OrgThemeGround *orgThemeGrounds(int *count)
{
    if (count)
        *count = int(std::size(kGrounds));
    return kGrounds;
}

const OrgThemeGround *orgThemeGround(QStringView desktopThemeId)
{
    for (const OrgThemeGround &g : kGrounds) {
        if (desktopThemeId == QStringView(g.id))
            return &g;
    }
    return nullptr;
}

std::optional<OrgAccentSet> orgAccentSetFor(const QColor &accent, const QString &desktopThemeId)
{
    const OrgThemeGround *g = orgThemeGround(desktopThemeId);
    if (!g || !accent.isValid())
        return std::nullopt;
    const int rgb = int(accent.rgb() & 0xFFFFFF);
    auto inkContrast = [g](int c) {
        return std::max(orgContrastRatio(c, g->controlInk), orgContrastRatio(c, g->textPrimary));
    };
    const auto fill = moveLightness(rgb, [&](int c) {
        return orgContrastRatio(c, g->bgPrimary) >= 3.0 && inkContrast(c) >= 4.5;
    });
    if (!fill)
        return std::nullopt;
    const int a = *fill;
    const int accentText = orgReadableOn(a, g->bgSelected, 4.5);
    if (orgContrastRatio(accentText, g->bgSelected) < 4.5)
        return std::nullopt;
    const int accentSoft = orgMix(g->bgSecondary, a, fitT(g->bgSecondary, g->accent, g->accentSoft));
    const int accentSoftInk = orgReadableOn(a, accentSoft, 4.5);
    if (orgContrastRatio(accentSoftInk, accentSoft) < 4.5)
        return std::nullopt;
    const int mention = orgMix(g->bgPrimary, a, fitT(g->bgPrimary, g->accent, g->mention));
    double t = fitT(g->bgPrimary, g->accent, g->bgMessageOwn);
    int own = orgMix(g->bgPrimary, a, t);
    while (orgContrastRatio(g->textPrimary, own) < 4.5 && t > 0.0) {
        t = std::max(0.0, t - 0.01);
        own = orgMix(g->bgPrimary, a, t);
    }
    return OrgAccentSet{rgbColor(a), rgbColor(accentText), rgbColor(accentSoft),
                        rgbColor(accentSoftInk), rgbColor(mention), rgbColor(own)};
}

QColor orgAccentFor(const QColor &accent, const QString &desktopThemeId)
{
    const auto set = orgAccentSetFor(accent, desktopThemeId);
    return set ? set->accent : QColor();
}

QString desktopThemeIdFor(const QString &androidTheme, bool darkMode)
{
    if (androidTheme == u"ember" || androidTheme == u"warm" || androidTheme == u"vivid"
        || androidTheme == u"paper")
        return androidTheme;
    if (androidTheme == u"system")
        return darkMode ? QStringLiteral("vivid") : QStringLiteral("paper");
    return QString();
}

} // namespace talq::org
