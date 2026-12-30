#include "PainterTheme.h"
#include "CodeCopyLogic.h"
#include <QPainter>
#include <QPainterPath>
#include <QtMath>

// 8-color palette matching MessageBubble.qml authorColor()
static const QColor s_authorPalette[] = {
    QColor("#14b8a6"), QColor("#e07060"), QColor("#f0a050"), QColor("#5ec76a"),
    QColor("#9b7cd4"), QColor("#e87aae"), QColor("#50b8c8"), QColor("#5a9ecf")
};

// 6-color topic palette matching Theme.qml topicPalette
static const QColor s_topicPalette[] = {
    QColor("#14b8a6"), QColor("#e07060"), QColor("#f0a050"),
    QColor("#5ec76a"), QColor("#9b7cd4"), QColor("#e87aae")
};

namespace {
struct Palette {
    const char *bg, *side, *bg2, *surface, *sel, *hover, *line;
    const char *tx, *tx2, *tx3;
    const char *teal, *own, *amber, *clay, *green, *tealInk;
    int ambientAlpha;   // strength of the accent ambient behind the thread
    // Rich-text body tokens. The three dark themes keep the exact hexes that
    // used to be hardcoded in Message.cpp (they measure 4.5-13:1 there, so
    // there is nothing to fix and no reason to churn their look); only Paper
    // is re-derived, where the dark-tuned values were unreadable.
    const char *mention, *link, *codeBg;
    // The grey fill of a muted unread count (mutedBadge). Its ink is textPrimary on all four
    // (inkOn: 4.7:1 or better), and the fill stands 2.1:1 or more off every sidebar ground
    // (bgSidebar, bgHover, bgSelected) and off the amber and danger counts. On Paper it is as
    // light as the teal count (1.3:1): there the two differ by hue AND by ink, light on the teal,
    // dark on the grey.
    const char *mutedFill;
    // The "out of office" light blue (outOfOffice): a shift-status colour painted as a marker, an
    // outline AND as text (the call screen's chip line), so it clears 4.5:1 on every ground like
    // online/amber. Hue ~200 on all four. The three dark themes share one value (6.4:1 or better
    // on every ground); Paper takes a deeper blue of the same hue, since no light blue reaches 4.5:1
    // on cream (4.7:1 on its worst ground).
    const char *outOfOffice;
};
// Ported verbatim from the approved mockup (mockups/talq-redesign.html).
// AA sweep 2026-08-18. PRODUCT.md commits to WCAG AA "across every theme" and
// adds that the commitment holds "even where they constrain the warm
// aesthetic". An audit of every token pair the painters actually put together
// found 40 failures. Three values move per dark theme, each by the SMALLEST
// step that clears 4.5:1 with headroom, hue and saturation preserved:
//
//   tx3  the muted tier (textTime + textMuted + systemMsg -- one value, three
//        roles) scored 2.4-4.5:1. Timestamps and system messages are content,
//        not decoration, so the 4.5 bar applies. Lifted only as far as the
//        CHROME grounds demand; the own-bubble is handled below instead, so
//        the muted tier stays clearly below tx2 and the hierarchy survives.
//   own  the sent-bubble fill. It is the one ground where a muted ink could
//        not be rescued without flattening tx2/tx3 together, so the fill
//        deepens instead. DESIGN.md asks that "'mine' reads by hue, not a
//        loud fill", and a deeper fill of the SAME hue is more on-brief, not
//        less; measured dE against the chat ground is 15.7-21.4, so "mine"
//        still reads at a glance. This one step also fixed mention, link and
//        tx2 on that surface at once.
//   codeBg  #1f2937 was a cool slate at hue 215 -- a flat No-Gray Rule
//        violation ("no neutral or cool gray exists in any theme"). Rebuilt
//        on each theme's own ground hue, so the code panel is now warm like
//        everything else and still reads as its own surface (dE 12.5-22.0).
//
// link also lifts slightly and is now one shared value across the three dark
// themes (it was already shared); mention needed no change anywhere.
const Palette kEmber{
    "#221c16","#1d1813","#281f18","#322820","#382c1f","#2b221a","#3a3027",
    "#f6f1e8","#b4ab9c","#a1988b",
    "#1ac2af","#18312d","#f3a948","#ec8a64","#5fce72","#0e1817", 13,
    "#14b8a6","#62a3d1","#16110d",
    "#6e675e","#7cc8f2"};
const Palette kWarm{
    "#241d15","#1f1812","#2c2318","#382c1d","#3f311e","#2e2418","#43372a",
    "#f7f1e6","#bcae99","#a99e8b",
    "#1ecdb6","#17332d","#f6ad3e","#f08a62","#61d36f","#0e1817", 18,
    "#14b8a6","#62a3d1","#17120c",
    "#70695d","#7cc8f2"};
const Palette kVivid{
    "#271d12","#211810","#312517","#3d2e1b","#46341d","#342711","#4b3a23",
    "#fcf5e7","#c8b89a","#afa38a",
    "#21e3c8","#133630","#ffb84a","#ff9163","#66dd76","#06201c", 28,
    "#14b8a6","#62a3d1","#19120a",
    "#746c60","#7cc8f2"};
// Paper's three are re-derived, not inherited: measured against BOTH bubble
// fills this theme actually paints (bgSurface #fffdf5 for a peer's bubble,
// bgMessageOwn #d7ece6 for your own), the dark values scored 2.02-2.85:1 and
// the slate code fill 1.22:1. These clear 4.5:1 on both with headroom --
// mention 6.36/5.25, link 6.75/5.57, code text 13.98:1 -- while staying in
// the same teal/blue families and, for the code fill, in Paper's warm range
// instead of the cool slate that clashed with it anyway.
// Paper's four moves are all "darken for a light ground". tx3 for the same
// muted-tier reason as the dark themes (3.48:1). The other three are the
// semantic colours, which are painted as TEXT and not only as dots: amber and
// online carry the header's away/presence subtitle (HeaderPainter), danger
// carries the failed-send status and time (ChatPainter). On Paper they
// measured 2.40-3.23:1 -- the worst text in the app after the code panel.
// Darkening also strictly improves their OTHER role as badge/dot fills on a
// light ground, so no call site had to change and no token had to split.
const Palette kPaper{
    "#fbf6ed","#f3eddf","#efe8d8","#fffdf5","#e9e0cd","#efe8d8","#e1d8c4",
    "#1a1613","#5f5a52","#666055",
    "#0d9488","#d7ece6","#855615","#9e462d","#296d33","#fffdf5", 14,
    "#0c6a5f","#1d5f8a","#ece2cd",
    "#9f988c","#17669a"};

const Palette &paletteFor(PainterTheme::Theme t) {
    switch (t) {
    case PainterTheme::Theme::Ember: return kEmber;
    case PainterTheme::Theme::Warm:  return kWarm;
    case PainterTheme::Theme::Paper: return kPaper;
    case PainterTheme::Theme::Vivid: default: return kVivid;
    }
}

// WCAG 2.x relative luminance / contrast ratio (the standard formula: sRGB
// channels linearised, weighted 0.2126/0.7152/0.0722; contrast is the two
// luminances' (L+0.05) ratio, lighter over darker). Used by inkOn() to pick
// the readable ink per fill instead of one ink calibrated for a single hue.
double srgbChannelToLinear(int channel8)
{
    const double c = channel8 / 255.0;
    // Breakpoint deliberately 0.04045, not the 0.03928 the WCAG prose quotes:
    // 0.04045 is the real IEC 61966-2-1 sRGB breakpoint (where the linear and
    // gamma segments meet exactly), and the two values are output-identical
    // for every 8-bit channel anyway -- they only diverge for channel values
    // strictly between 10.0164 and 10.3148, an empty integer range. Not a typo.
    return c <= 0.04045 ? c / 12.92 : qPow((c + 0.055) / 1.055, 2.4);
}

double relativeLuminance(const QColor &c)
{
    return 0.2126 * srgbChannelToLinear(c.red())
         + 0.7152 * srgbChannelToLinear(c.green())
         + 0.0722 * srgbChannelToLinear(c.blue());
}

double contrastRatio(const QColor &a, const QColor &b)
{
    const double la = relativeLuminance(a);
    const double lb = relativeLuminance(b);
    const double hi = qMax(la, lb);
    const double lo = qMin(la, lb);
    return (hi + 0.05) / (lo + 0.05);
}

// Linear blend a->b, matching AppStyle's mix(): used to derive a tint from two
// theme tokens so no derived colour is ever a hardcoded hex.
QColor mixColor(const QColor &a, const QColor &b, qreal t)
{
    return QColor::fromRgbF(a.redF()   + (b.redF()   - a.redF())   * t,
                            a.greenF() + (b.greenF() - a.greenF()) * t,
                            a.blueF()  + (b.blueF()  - a.blueF())  * t);
}

// Source-over composite of a translucent colour onto an opaque one, so a
// ground that is painted UNDER a wash can be measured as what the eye sees
// rather than as the bare fill.
QColor blendOver(const QColor &base, const QColor &over)
{
    const double a = over.alphaF();
    return QColor::fromRgbF(base.redF()   * (1 - a) + over.redF()   * a,
                            base.greenF() * (1 - a) + over.greenF() * a,
                            base.blueF()  * (1 - a) + over.blueF()  * a);
}
} // namespace

PainterTheme::PainterTheme(Theme t, qreal fontScale)
    : theme(t), m_fontScale(fontScale)
{
    const Palette &p = paletteFor(t);
    isLight = (t == Theme::Paper);

    bgPrimary    = QColor(p.bg);
    bgSidebar    = QColor(p.side);
    bgSecondary  = QColor(p.bg2);
    bgSurface    = QColor(p.surface);
    bgSelected   = QColor(p.sel);
    bgHover      = QColor(p.hover);
    bgMessageOwn = QColor(p.own);
    divider      = QColor(p.line);

    textPrimary   = QColor(p.tx);
    textSecondary = QColor(p.tx2);
    textTime      = QColor(p.tx3);
    textMuted     = QColor(p.tx3);
    systemMsg     = QColor(p.tx3);

    accent      = QColor(p.teal);
    unreadBadge = QColor(p.teal);
    mutedBadge  = QColor(p.mutedFill);
    controlInk  = QColor(p.tealInk);
    amber       = QColor(p.amber);
    online      = QColor(p.green);
    outOfOffice = QColor(p.outOfOffice);
    success     = QColor(p.green);
    danger      = QColor(p.clay);

    mention = QColor(p.mention);
    link    = QColor(p.link);
    codeBg  = QColor(p.codeBg);

    // Accent as TEXT: corrected against the worst ground it is painted on.
    // The sidebar rows are that worst case (the unread timestamp sits on
    // bgSelected / bgHover / bgSidebar), so correcting for bgSelected covers
    // the others too.
    accentText = readableOn(accent, bgSelected);

    // Author identity as TEXT, corrected against the ground the name is
    // ACTUALLY drawn on. That is not the bubble: LayoutEngine places
    // ml.nameRect at the current y and only THEN advances past it, so the
    // name sits strictly ABOVE bubbleRect and lands on bgPrimary. Correcting
    // against bgSurface (this code's first attempt) undershot on Paper, where
    // bgPrimary #fbf6ed is darker than bgSurface #fffdf5 -- all eight hues
    // measured 4.28-4.47 on the real ground while reading 4.52-4.73 on the
    // bubble they were tuned for, i.e. the fix missed the bar on the one
    // theme it was written for.
    //
    // The thread also carries the ambient accent wash behind it, so the true
    // worst case is bgPrimary composited with that wash at its peak alpha.
    // Correcting against both grounds in turn costs nothing: readableOn
    // returns its input untouched when it already clears the bar, and both
    // grounds sit on the same side of mid-luminance, so the second pass can
    // only continue in the same direction, never fight the first.
    glow = accent;                       // halo color for state
    ambient = accent;                    // soft tint behind the thread
    ambient.setAlpha(p.ambientAlpha);

    // MUST come after `ambient` is assigned, immediately above. Placing this
    // block earlier -- where the other derived tokens sit -- read a
    // default-constructed `ambient` and silently produced inks corrected
    // against a garbage ground: they measured 4.20-4.29 against the real one
    // instead of clearing 4.5. Nothing about the code LOOKED wrong; the
    // conformance test is what caught it. Keep derived-from-derived values
    // last, and keep them in dependency order.
    // The calm accent tint behind a selected / unread topic chip, and the ink
    // that reads on it. TopicTabBar used to blend this locally and then put
    // the RAW accent on top, which measured 2.51:1 on Paper -- the worst text
    // left in the app after the main sweep. A tint and the ink that goes on it
    // belong together, so both live here now and the chip just uses them.
    // Note the argument order. TopicTabBar's local helper was
    // blend(fg, bg, a) = fg*a + bg*(1-a), i.e. 18% accent over the bar; mixColor
    // interpolates TOWARD its second argument, so the faithful port is
    // mixColor(bgSecondary, accent, 0.18), not mixColor(accent, bgSecondary, ...).
    // Getting it backwards yields 82% accent -- a loud saturated chip, which is
    // precisely the "too aggressive" look the calm style replaced. The contrast
    // test passed either way (both are readable with the right ink), so only
    // reading the emitted value caught it: right contrast, wrong colour.
    accentSoft    = mixColor(bgSecondary, accent, 0.18);
    accentSoftInk = readableOn(accent, accentSoft);

    // The reply-quote inset: a faint textPrimary wash over the bubble, so its
    // real ground differs between a peer bubble and your own. ChatPainter
    // paints the quoted author's name in accent on top; on your own bubble
    // that measured 2.69:1. Both variants precomputed, matching the alpha
    // ChatPainter uses (16 on the light theme, 14 on the dark ones).
    {
        QColor wash = textPrimary;
        wash.setAlpha(isLight ? 16 : 14);
        quoteInkPeer = readableOn(accent, blendOver(bgSurface,    wash));
        quoteInkOwn  = readableOn(accent, blendOver(bgMessageOwn, wash));
    }

    const QColor threadGround = blendOver(bgPrimary, ambient);
    for (int i = 0; i < 8; ++i) {
        // Correct against the bare ground first, then against the washed one.
        // readableOn returns its input untouched when it already clears the
        // bar, so the second pass only moves the hues the wash actually
        // threatens, and both grounds sit the same side of mid-luminance so
        // it can only continue in the same direction, never undo the first.
        QColor ink = readableOn(s_authorPalette[i], bgPrimary);
        m_authorInk[i] = readableOn(ink, threadGround);
    }

    fontSizeTiny   = qRound(11 * fontScale);
    fontSizeSmall  = qRound(12 * fontScale);
    fontSizeNormal = qRound(14 * fontScale);
    fontSizeLarge  = qRound(16 * fontScale);
}

// Compatibility shim: existing call sites pass a darkMode bool.
PainterTheme::PainterTheme(bool darkMode, qreal fontScale)
    : PainterTheme(darkMode ? Theme::Vivid : Theme::Paper, fontScale) {}

QColor PainterTheme::readableOn(const QColor &c, const QColor &ground, double minRatio)
{
    if (contrastRatio(c, ground) >= minRatio)
        return c;   // already fine -- never move a value that does not need it

    // Move lightness only. Which DIRECTION is decided by the ground, not by
    // the colour: on a light ground the only way up is darker, and vice
    // versa. Saturation is held so the hue keeps its identity and its
    // punch; dropping saturation would desaturate toward gray and walk
    // straight into the No-Gray Rule.
    // float, not qreal: Qt 6 changed the ...F colour accessors to float.
    float h = 0, s = 0, l = 0, a = 1;
    c.getHslF(&h, &s, &l, &a);
    const float hue = (h < 0 ? 0.0f : h);   // achromatic reports -1

    // Search BOTH directions and take whichever reaches the bar with the
    // SMALLER move, rather than picking a direction up front from
    // "is the ground lighter than mid-grey".
    //
    // That shortcut was wrong at the edges and it is worth spelling out why,
    // because it looks obviously right: darkening to black tops out at
    // (Lg+0.05)/0.05 while lightening to white tops out at 1.05/(Lg+0.05),
    // and those cross at ground luminance ~0.179, not 0.5. For a ground
    // between roughly 0.18 and 0.5 -- a mid-tone, which no CURRENT theme has
    // but a future one easily could -- the old code committed to darkening
    // when only lightening could ever clear the bar, and returned a
    // best-effort colour that silently missed. Searching both removes the
    // guess entirely.
    QColor best = c;
    double bestRatio = contrastRatio(c, ground);
    for (int i = 1; i <= 100; ++i) {
        const float step = i / 100.0f;
        for (const float nl : { l - step, l + step }) {
            if (nl < 0.0f || nl > 1.0f)
                continue;
            const QColor cand = QColor::fromHslF(hue, s, nl, a);
            const double r = contrastRatio(cand, ground);
            if (r > bestRatio) { bestRatio = r; best = cand; }
            if (r >= minRatio)
                return cand;      // first hit == smallest move in either direction
        }
    }
    // Neither direction can reach the bar (an extreme ground, e.g. a fill of
    // mid luminance against a hue that cannot escape it without losing its
    // identity). Return the best found rather than the untouched input, so
    // the result is at least the most readable version available -- and the
    // conformance test will fail loudly rather than this passing silently.
    return best;
}

QColor PainterTheme::authorInk(const QString &actorId) const
{
    // Shares authorPaletteIndex() with authorColor() rather than repeating the
    // hash. The first version of this function re-typed it from memory as
    // textbook djb2 (<<5) + hash, i.e. x33 -- but this app's identity hash is
    // (<<5) - hash, i.e. x31, matching Theme.qml/MessageBubble.qml. Roughly
    // seven of every eight actorIds landed on a DIFFERENT palette entry, so a
    // person's name and the avatar drawn beside it showed unrelated hues.
    // Nothing caught it, because either index yields a contrast-corrected
    // colour. One function, one hash, so the two cannot disagree again.
    return m_authorInk[authorPaletteIndex(actorId)];
}

QColor PainterTheme::authorInkAt(int index) const
{
    return m_authorInk[qBound(0, index, 7)];
}

int PainterTheme::authorPaletteIndex(const QString &actorId)
{
    // djb2 as this project has always computed it (x31), matching
    // Theme.qml stringHash / MessageBubble.qml authorColor.
    uint32_t hash = 5381;
    for (int i = 0; i < actorId.length(); ++i)
        hash = ((hash << 5) - hash) + actorId.at(i).unicode();
    return static_cast<int>(hash % 8);
}

QString PainterTheme::richTextStyleSheet() const
{
    // <code>/<pre> set BOTH fill and ink. Ink is not left to the paint-time
    // palette on purpose: the old markup set only the fill, and the ink that
    // fell through was textPrimary -- which is exactly how Paper ended up
    // painting near-black on a dark slate. Naming both keeps the pair
    // readable by construction rather than by coincidence of the two tokens.
    //
    // The `a` rule is likewise mandatory, not decorative. Qt resolves anchor
    // colour at setHtml time from the application palette, and MainWindow
    // deliberately repurposes QPalette::Link as a theme-token slot (it holds
    // theme.online, a presence green). Without this rule, stripping the old
    // inline link colour would silently render every message hyperlink green.
    //
    // `white-space:pre-wrap` on pre is what makes a code block WRAP. Qt's HTML
    // importer treats <pre> as QTextBlockFormat::nonBreakableLines, so without
    // it a long line never wraps: the block's idealWidth grew to the widest line
    // (1696px in one real message, in a bubble about 600px wide) and the fill
    // and text painted straight out of the bubble -- ChatPainter's ctx.clip is a
    // cull rect, not a painter clip. pre-wrap keeps every space, tab and
    // indentation exactly as pre does, and breaks at word boundaries or, for an
    // unbroken token (a path, a base64 blob), anywhere: the document's default
    // wrap mode is already WrapAtWordBoundaryOrAnywhere, measured on Qt 6.10.1.
    // Do NOT "fix" it with setDefaultTextOption(WordWrap): that mode is a
    // regression here, the long token overflows again.
    //
    // Since then a code block at the TOP level of a message is laid out
    // unwrapped again, per block, by talq::layOutCodeUnwrapped (BodyDoc.h), and
    // the chat clips and scrolls it sideways (CodeScrollLogic.h): wrapping tore
    // column-aligned output apart. This rule still wraps the code in quotes and
    // lists. Do not swap it for white-space:pre, which would unwrap those too.
    //
    // `margin-right` on pre reserves the strip the copy chip sits in (see
    // CodeCopyLogic.h for why it is a gutter and not an overlay). Qt ignores CSS
    // padding on a block, but a margin is honoured: it is left out of the
    // painted fill, and counted by idealWidth so the bubble grows to include it.
    // The number is kCodeChipGutter, shared with the chip's own geometry.
    QString css = QStringLiteral(
        "pre { background-color:%1; color:%2; font-family:Consolas,monospace;"
        " white-space:pre-wrap; margin-right:%5px }"
        " code { background-color:%1; color:%2; font-family:Consolas,monospace }"
        " a { color:%3 }"
        " .mention { color:%4 }")
        .arg(codeBg.name(), textPrimary.name(), link.name(), mention.name(),
             QString::number(talq::kCodeChipGutter));

    // ---- Markdown blocks (src/core/MarkdownHtml.cpp emits the tags; this is the
    // ONLY place they get a colour or a size -- the stored HTML has neither).
    // Every rule below was measured in QTextDocument (Qt 6.10.1) with
    // markdown-shots; what Qt does NOT do is why the markup is what it is:
    //   * headings are always <h6 class='h4|h5|h6'>: Qt ignores a style sheet
    //     font-size on h4/h5 (the tag's own default wins) and honours it on h6.
    //     Sizes follow the body font (Talk: 20/18/15 px over a 14-15 px body),
    //     so the font-size setting scales them.
    //   * a quote is a one-cell table, because a table cell is the only thing
    //     that takes a left border; a <blockquote> gets an indent and no bar.
    //   * a list's indent is Qt's 40px a level; the negative margin brings it to
    //     ~20px. Nested lists lose the 12px Qt puts above and below each.
    //   * a task list (ul.task) has no bullet: the item text starts with a box.
    const int body = fontSizeNormal;
    css += QStringLiteral(
        " h6 { font-weight:bold; margin-top:6px; margin-bottom:3px }"
        " h6.h4 { font-size:%1px } h6.h5 { font-size:%2px } h6.h6 { font-size:%3px }"
        " td.q { border-left-width:3px; border-left-style:solid; border-left-color:%4;"
        " padding-left:10px; color:%5 }"
        " ul, ol { margin-top:3px; margin-bottom:3px; margin-left:-20px }"
        " ul ul, ul ol, ol ul, ol ol { margin-top:0px; margin-bottom:0px }"
        " ul.task, ol.task { list-style-type:none; margin-left:-40px }"
        " li ul.task, li ol.task { margin-left:-20px }"
        " hr { background-color:%4; color:%4; margin-top:6px; margin-bottom:6px }"
        " table { border-color:%4; border-style:solid; border-collapse:collapse }"
        " th { background-color:%6; font-weight:bold }")
        .arg(QString::number(qRound(body * 1.4)), QString::number(qRound(body * 1.25)),
             QString::number(qRound(body * 1.1)), textMuted.name(), textSecondary.name(),
             bgSurface.name());
    return css;
}

QString PainterTheme::themeId(Theme t)
{
    switch (t) {
    case Theme::Ember: return QStringLiteral("ember");
    case Theme::Warm:  return QStringLiteral("warm");
    case Theme::Paper: return QStringLiteral("paper");
    case Theme::Vivid: default: return QStringLiteral("vivid");
    }
}

QString PainterTheme::themeLabel(Theme t)
{
    switch (t) {
    case Theme::Ember: return QStringLiteral("Ember");
    case Theme::Warm:  return QStringLiteral("Warm");
    case Theme::Paper: return QStringLiteral("Paper");
    case Theme::Vivid: default: return QStringLiteral("Vivid");
    }
}

PainterTheme::Theme PainterTheme::themeFromId(const QString &id, Theme fallback)
{
    if (id == QLatin1String("ember")) return Theme::Ember;
    if (id == QLatin1String("warm"))  return Theme::Warm;
    if (id == QLatin1String("vivid")) return Theme::Vivid;
    if (id == QLatin1String("paper")) return Theme::Paper;
    return fallback;
}

PainterTheme::Theme PainterTheme::cycle(Theme t)
{
    switch (t) {
    case Theme::Ember: return Theme::Warm;
    case Theme::Warm:  return Theme::Vivid;
    case Theme::Vivid: return Theme::Paper;
    case Theme::Paper: default: return Theme::Ember;
    }
}

QColor PainterTheme::authorColor(const QString &actorId)
{
    // The hash itself lives in authorPaletteIndex() so authorInk() cannot
    // drift from it (it once did -- see the note there).
    return s_authorPalette[authorPaletteIndex(actorId)];
}

int PainterTheme::authorPaletteSize()
{
    return static_cast<int>(sizeof(s_authorPalette) / sizeof(s_authorPalette[0]));
}

QColor PainterTheme::authorPaletteAt(int index)
{
    return s_authorPalette[qAbs(index) % authorPaletteSize()];
}

QColor PainterTheme::inkOn(const QColor &fill) const
{
    return contrastRatio(fill, controlInk) >= contrastRatio(fill, textPrimary)
        ? controlInk : textPrimary;
}

PainterTheme::FloatingButtonColors PainterTheme::floatingButton() const
{
    FloatingButtonColors c;
    c.fill       = bgSurface;      // calm inside; the ring does the finding
    c.fillHover  = bgHover;        // one rung up the ladder
    c.ring       = textSecondary;  // AA against every ground (conformance suite)
    c.ringHover  = textPrimary;
    c.glyph      = textPrimary;    // AA on bgSurface
    c.glyphHover = textPrimary;    // AA on bgHover
    return c;
}

QColor PainterTheme::topicColor(int index)
{
    constexpr int N = sizeof(s_topicPalette) / sizeof(s_topicPalette[0]);
    return s_topicPalette[qAbs(index) % N];
}

int PainterTheme::topicPaletteSize()
{
    return static_cast<int>(sizeof(s_topicPalette) / sizeof(s_topicPalette[0]));
}

QImage PainterTheme::cropToCircle(const QImage &source, int size)
{
    QImage scaled = source.scaled(size, size, Qt::KeepAspectRatioByExpanding,
                                  Qt::SmoothTransformation);
    int cx = (scaled.width() - size) / 2;
    int cy = (scaled.height() - size) / 2;
    if (cx > 0 || cy > 0)
        scaled = scaled.copy(cx, cy, size, size);

    QImage result(size, size, QImage::Format_ARGB32_Premultiplied);
    result.fill(Qt::transparent);
    {
        QPainter painter(&result);
        painter.setRenderHint(QPainter::Antialiasing);
        QPainterPath path;
        path.addEllipse(0, 0, size, size);
        painter.setClipPath(path);
        painter.drawImage(0, 0, scaled);
    }
    return result;
}

QImage PainterTheme::cropToRoundedSquare(const QImage &source, int size, int radius)
{
    // Guard first: QImage::scaled() on a null image logs a warning and returns
    // a null image, after which cropToCircle's recipe would still hand back a
    // BLANK size x size square. A caller that checks isNull() on the result
    // (the avatar caches do) must see "no picture" as null.
    if (source.isNull() || size <= 0)
        return QImage();

    QImage scaled = source.scaled(size, size, Qt::KeepAspectRatioByExpanding,
                                  Qt::SmoothTransformation);
    int cx = (scaled.width() - size) / 2;
    int cy = (scaled.height() - size) / 2;
    if (cx > 0 || cy > 0)
        scaled = scaled.copy(cx, cy, size, size);

    // size / 2 is the largest radius that still describes a rounded rectangle;
    // anything bigger would make QPainterPath overshoot into a lens shape.
    const qreal r = qBound(0, radius, size / 2);

    QImage result(size, size, QImage::Format_ARGB32_Premultiplied);
    result.fill(Qt::transparent);
    {
        QPainter painter(&result);
        painter.setRenderHint(QPainter::Antialiasing);
        QPainterPath path;
        path.addRoundedRect(QRectF(0, 0, size, size), r, r);
        painter.setClipPath(path);
        painter.drawImage(0, 0, scaled);
    }
    return result;
}

QString PainterTheme::formatRelativeTime(qint64 epochSecs)
{
    if (epochSecs <= 0)
        return {};

    QDateTime dt = QDateTime::fromSecsSinceEpoch(epochSecs);
    QDateTime now = QDateTime::currentDateTime();

    if (dt.date() == now.date())
        return dt.toString(QStringLiteral("HH:mm"));

    if (dt.date() == now.date().addDays(-1))
        return QStringLiteral("Yesterday");

    return dt.toString(QStringLiteral("dd MMM"));
}

QString PainterTheme::formatPreviewText(const QString &author, const QString &message)
{
    if (message.isEmpty())
        return {};
    // Collapse line breaks and tabs so the single-line preview shows the
    // first real content rather than bailing out at the first CRLF.
    QString flat = message;
    flat.replace(QLatin1Char('\r'), QLatin1Char(' '));
    flat.replace(QLatin1Char('\n'), QLatin1Char(' '));
    flat.replace(QLatin1Char('\t'), QLatin1Char(' '));
    while (flat.contains(QStringLiteral("  ")))
        flat.replace(QStringLiteral("  "), QStringLiteral(" "));
    flat = flat.trimmed();
    if (author.isEmpty())
        return flat;
    return author + QStringLiteral(": ") + flat;
}

static QFont interFont()
{
    // Inter is registered in main.cpp. If the registration failed for some
    // reason, Qt's default font is used as a silent fallback.
    // Cascadia Mono (Windows 11) and Consolas are for the box-drawing characters
    // Inter lacks: the font Windows would pick draws them much shorter than a
    // line. joinFrameLines (BodyDoc.h) closes what is left of the gap.
    QFont f(QStringList{ QStringLiteral("Inter"), QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas") });
    f.setHintingPreference(QFont::PreferFullHinting);
    return f;
}

QFont PainterTheme::bodyFont() const
{
    QFont f = interFont();
    f.setPixelSize(fontSizeNormal);
    return f;
}

QFont PainterTheme::nameFont() const
{
    QFont f = interFont();
    f.setPixelSize(fontSizeSmall);
    f.setWeight(QFont::DemiBold);
    return f;
}

QFont PainterTheme::timeFont() const
{
    QFont f = interFont();
    f.setPixelSize(fontSizeTiny);
    return f;
}

QFont PainterTheme::systemFont() const
{
    // Two-Lever Rule: no italics for hierarchy. System messages are
    // differentiated by the muted systemMsg color + tiny size, not slant.
    QFont f = interFont();
    f.setPixelSize(fontSizeTiny);
    return f;
}

QFont PainterTheme::dateSepFont() const
{
    QFont f = interFont();
    f.setPixelSize(fontSizeTiny);
    f.setWeight(QFont::DemiBold);
    return f;
}

