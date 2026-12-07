#pragma once

// Code-block sideways scroll -- the SINGLE source of truth for how far a wide
// code block can be scrolled, where its scrollbar sits, what a press on it
// means and which way a wheel moves it.
//
// WHY A BLOCK SCROLLS INSTEAD OF WRAPPING. A code block used to wrap
// (white-space:pre-wrap): it stayed inside its bubble, but anything laid out in
// columns -- an ASCII table, an mtr or ping summary, a box drawn with line
// characters -- was torn apart. So a code block at the top level of a message
// is laid out one source line per line (talq::createBodyDoc, BodyDoc.h), and
// when its widest line is wider than its panel the chat clips it to the panel
// and scrolls it sideways (ChatPainter). Prose, and code that fits, lay out
// exactly as before.
//
// WHY THE OFFSET IS VIEW STATE. The offset lives in ChatPainter, keyed by
// (message id, code block ordinal), and is clamped by clampCodeScroll on every
// read: a MessageLayout is cached and reused, and a resize changes how far a
// block can go. Nothing here is stored in a MessageLayout, whose rects
// translateLayoutY shifts by hand.
//
// Plain doubles, no Qt, like CodeCopyLogic.h: paint, hit-test, the drag and the
// wheel all call these, and the test needs no font stack.
namespace talq {

// Room after the end of the longest line when scrolled all the way. A <pre> has
// no padding (Qt ignores CSS padding on a block), so without it the last
// character would sit hard against the panel's edge.
constexpr double kCodeScrollEndPad = 8.0;
// A block scrolls only when its widest line is wider than its panel by more than
// this, so a sub-pixel difference between two measurements never offers a
// scrollbar for nothing.
constexpr double kCodeScrollTolerance = 1.0;
// The scrollbar under the panel: a gap, then the drawn bar.
constexpr double kCodeScrollBarGap = 2.0;
constexpr double kCodeScrollBarThickness = 4.0;
// The strip under a scrolling panel that belongs to its scrollbar: a press
// anywhere in it grabs the bar (the drawn bar alone is a 4px target). The
// layout keeps at least this much room under such a block: between blocks a
// <pre>'s own 12px bottom margin holds it, and when the block ends the message
// createBodyDoc gives the document this much bottom margin (Qt adds no margin
// after the last block).
constexpr double kCodeScrollStrip = 8.0;
static_assert(kCodeScrollStrip >= kCodeScrollBarGap + kCodeScrollBarThickness,
              "the strip must hold the gap and the bar");
// The thumb never gets narrower than this, so a very long line keeps a thumb
// that can still be grabbed.
constexpr double kCodeScrollMinThumb = 24.0;
// Pixels per wheel notch (120 units of angleDelta): the chat's own vertical step.
constexpr double kCodeScrollWheelPx = 40.0;

// How far a block whose widest line is `contentWidth` can be scrolled inside a
// panel `viewWidth` wide: 0 when it fits, else to its end plus the end pad.
inline double codeScrollMax(double contentWidth, double viewWidth)
{
    if (!(viewWidth > 0.0) || !(contentWidth > viewWidth + kCodeScrollTolerance))
        return 0.0;
    return contentWidth - viewWidth + kCodeScrollEndPad;
}

// The offset that is actually used: inside [0, maxOffset]. Every read of a
// stored offset goes through this (the maximum changes with the width), and a
// NaN reads as 0.
inline double clampCodeScroll(double offset, double maxOffset)
{
    if (!(maxOffset > 0.0) || !(offset > 0.0))
        return 0.0;
    return offset < maxOffset ? offset : maxOffset;
}

struct CodeScrollBar {
    bool   visible = false;
    double x = 0, y = 0, w = 0, h = 0;   // the track, drawn under the panel
    double thumbX = 0, thumbW = 0;       // the thumb, on the track
    double hitY = 0, hitH = 0;           // the strip a press grabs (track's x and width)
};

// The scrollbar of a block whose VISIBLE panel is (px,py,pw,ph), in whatever
// space the caller works in; the result is in the same space.
//
//  * Under the panel, never over its last line: the track starts
//    kCodeScrollBarGap below the panel and spans the panel's width.
//  * The thumb is to the track what the panel is to everything that can be
//    scrolled through it, but never narrower than kCodeScrollMinThumb.
//  * Hidden when the block fits.
inline CodeScrollBar layoutCodeScrollBar(double px, double py, double pw, double ph,
                                         double contentWidth, double offset)
{
    CodeScrollBar b;
    const double maxOffset = codeScrollMax(contentWidth, pw);
    if (!(maxOffset > 0.0) || !(ph > 0.0))
        return b;

    b.visible = true;
    b.x = px;
    b.w = pw;
    b.y = py + ph + kCodeScrollBarGap;
    b.h = kCodeScrollBarThickness;

    double tw = pw * pw / (pw + maxOffset);
    if (tw < kCodeScrollMinThumb) tw = kCodeScrollMinThumb;
    if (tw > pw) tw = pw;
    b.thumbW = tw;
    b.thumbX = px + (pw - tw) * (clampCodeScroll(offset, maxOffset) / maxOffset);

    b.hitY = py + ph;
    b.hitH = kCodeScrollStrip;
    return b;
}

// Is (x,y) on the scrollbar's strip? The whole strip under the panel counts,
// not just the drawn 4px.
inline bool codeScrollBarHit(const CodeScrollBar &b, double x, double y)
{
    return b.visible && x >= b.x && x <= b.x + b.w
        && y >= b.hitY && y <= b.hitY + b.hitH;
}

// Is x on the thumb (the strip's height is codeScrollBarHit's business)?
inline bool codeScrollThumbHit(const CodeScrollBar &b, double x)
{
    return b.visible && x >= b.thumbX && x <= b.thumbX + b.thumbW;
}

// Where along the thumb a press holds it: where it landed when it landed on the
// thumb; the thumb's middle when it landed on the bare track, which first jumps
// the thumb's middle to the pointer -- what the chat's own scrollbar does.
inline double codeScrollGrabOffset(const CodeScrollBar &b, double x)
{
    return codeScrollThumbHit(b, x) ? x - b.thumbX : b.thumbW / 2.0;
}

// The offset that puts the thumb's left edge at `thumbLeft` (a drag: the pointer
// minus codeScrollGrabOffset). Clamped, so dragging past either end stops there.
inline double codeScrollOffsetForThumb(const CodeScrollBar &b, double thumbLeft,
                                       double maxOffset)
{
    const double travel = b.w - b.thumbW;
    if (!b.visible || !(travel > 0.0))
        return 0.0;
    return clampCodeScroll((thumbLeft - b.x) / travel * maxOffset, maxOffset);
}

// The sideways step, in px, that a wheel event asks of a code block under the
// pointer; 0 when the event is not sideways (it then scrolls the chat as it
// always did).
//
//  * A horizontal wheel, a tilt or a mostly sideways touchpad swipe: its x.
//  * Shift + an ordinary wheel: its y. Qt does not swap the axes for Shift on
//    Windows, so this is done here; a platform that does swap them already
//    reports x.
//
// The sign is the chat's vertical one (-delta / 120 * 40): Qt reports a positive
// delta for up and for LEFT, so a positive x and Shift + wheel up both move
// towards the start of the line.
inline double codeScrollWheelStep(int angleX, int angleY, bool shift)
{
    const int ax = angleX < 0 ? -angleX : angleX;
    const int ay = angleY < 0 ? -angleY : angleY;
    int a = 0;
    if (ax > ay)
        a = angleX;
    else if (shift)
        a = angleY;
    if (a == 0)
        return 0.0;
    return -a / 120.0 * kCodeScrollWheelPx;
}

} // namespace talq
