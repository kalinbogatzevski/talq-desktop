#pragma once
// The one-tap "Unread" button beside the chat list's search field (#190), and its shortcut.
//
// It is a SHORTCUT to the funnel menu's "Unread" view, never a second filter: it changes the
// same stored filter the menu does (Sidebar/filterMode, synced as list_filter), so the list,
// persistence and settings sync cannot disagree with it. What it adds is a way back:
//
//   view is not Unread  -> switch to Unread, and remember the view that was on
//   view is Unread      -> go back to the remembered view (All when none is remembered)
//
// Only a TAP remembers. Any other change of the view (a pick in the menu, a synced value from
// another device) forgets it, so "back" after Unread was reached some other way means All, and
// a stale view from an earlier tap can never come back. The memory is in this process only:
// after a restart "back" is All. Same rule as TalQ for Android.
//
// The values are SidebarPainter::FilterMode numbers, passed in as plain ints so this header
// needs neither Qt nor the painter.

namespace talq::unreadtoggle {

struct Tap {
    int mode;        // the view to switch to
    int remembered;  // what "back" will mean afterwards
};

inline Tap tap(int current, int remembered, int unreadMode, int allMode)
{
    if (current != unreadMode)
        return { unreadMode, current };
    // A remembered Unread cannot happen through tap(), but would make the button a no-op.
    const int back = remembered != unreadMode ? remembered : allMode;
    return { back, allMode };
}

} // namespace talq::unreadtoggle
