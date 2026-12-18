#pragma once
#include <QPixmap>
#include <QString>

namespace talq {

// The start-up splash picture, 380 x 280 logical pixels at `dpr`: the release line's own
// background (":/splash/<codename>.jpg", when there is one) under a dark wash, the logo, the
// app's name and `versionText`. Shared by the start-up splash and the About window the
// codename pill opens, so both always show the same picture.
QPixmap splashArt(const QPixmap &logo, const QString &versionText, qreal dpr);

// The splash's logical size.
inline constexpr int kSplashW = 380;
inline constexpr int kSplashH = 280;

} // namespace talq
