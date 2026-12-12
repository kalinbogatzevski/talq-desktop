#pragma once

#include <QColor>
#include <QList>
#include <QPixmap>
#include <QPainter>
#include <QSizeF>
#include <QString>

// The pattern behind a conversation's messages: seamless picture tiles of
// line drawings, shown at 360 logical pixels per side. Picked in
// Settings > General > Chat background; Plain draws nothing. Faint on purpose:
// the bubbles, day rows and system lines stay what the eye finds first.
//
// One tile per (pattern, ink, devicePixelRatio) is baked once and cached; callers
// blit it into a cached background pixmap, never per paint.
namespace ChatPattern {

enum class Kind { Festive, Doodles, Nature, Shapes, Plain };

// QSettings key, next to the theme's.
inline QString settingsKey() { return QStringLiteral("Appearance/chatPattern"); }

// What applies until the user picks one: by the date, as TalQ for Android does.
// Festive from 1 December to 6 January (Christmas, New Year, Epiphany), Doodles
// the rest of the year. A picked pattern never changes by itself.
Kind seasonalKind(int month, int day);
Kind defaultKind();                      // seasonalKind() of today's local date

QList<Kind> all();                       // in the order the picker lists them
QString id(Kind k);                      // "festive", "doodles", "nature", "shapes", "plain"
Kind fromId(const QString &id);          // an unknown or empty id gives defaultKind()
QString label(Kind k);
QString description(Kind k);

// How strongly the drawings show: a share of the theme's text colour over its
// ground. Paper (a light ground) takes a little more than the dark themes.
qreal inkAlpha(bool lightTheme);

// The repeating tile in the opaque `ink`, at `dpr`; a null pixmap for Plain.
// Cached (a few tiles), so cheap to ask for again.
QPixmap tile(Kind k, const QColor &ink, qreal dpr);

// Paints the pattern over an area of `logicalSize` starting at the painter's
// origin, at `alpha` (see inkAlpha; a preview may pass more). Does nothing for Plain.
void paint(QPainter &p, const QSizeF &logicalSize, Kind k, const QColor &ink,
           qreal alpha, qreal dpr);

}  // namespace ChatPattern
