#pragma once
#include <QPixmap>
#include <QString>

class QPainter;

namespace talq {

// The start-up splash picture, 380 x 280 logical pixels at `dpr`: the release line's own
// background (":/splash/<codename>.jpg", when there is one), the logo, the app's name and `versionText`. Shared by the start-up splash and the About window the
// codename pill opens, so both always show the same picture.
QPixmap splashArt(const QPixmap &logo, const QString &versionText, qreal dpr);

// The splash's logical size.
inline constexpr int kSplashW = 380;
inline constexpr int kSplashH = 280;

// Two small figures under the version that go up and down in turn, for a release line that has
// them (":/splash/<codename>-left.png" and "-right.png", transparent). Drawn in the splash's own
// 380 x 280 coordinates for the moment `seconds`; at 0 they stand level. False when there are none.
bool drawSplashPair(QPainter &p, double seconds);
inline constexpr double kPairTop = 219, kPairH = 34, kPairSwing = 3, kPairGap = 5;

} // namespace talq
