#pragma once

// The order topics are listed in, and which of them a bar of a given width shows.
// Pure Qt-Core. Test: topic-title-test.

#include <QVector>

namespace talq::topicorder {

// The order to show: `wanted` (the model's), or, while `hold` is set, the one already on screen. Held,
// a topic that is gone leaves, and a new one joins at the end, so no other topic moves under the pointer.
inline QVector<int> held(const QVector<int> &current, const QVector<int> &wanted, bool hold)
{
    if (!hold || current.isEmpty())
        return wanted;
    QVector<int> out;
    for (int id : current)
        if (wanted.contains(id)) out.append(id);
    // Another chat's topics: nothing of the old order is left to hold (General is in every chat).
    if (out.size() <= 1)
        return wanted;
    for (int id : wanted)
        if (!out.contains(id)) out.append(id);
    return out;
}

// Indexes of the chips to show, in order: as many as fit from the left. `open` (or -1) is always one of
// them: when it is past the edge, it takes the place of the last ones that fit.
inline QVector<int> fitting(const QVector<int> &widths, int avail, int gap, int open)
{
    QVector<int> out;
    int used = 0;
    for (int i = 0; i < widths.size(); ++i) {
        const int w = widths[i] + (out.isEmpty() ? 0 : gap);
        if (used + w > avail) break;
        used += w;
        out.append(i);
    }
    if (open < 0 || open >= widths.size() || out.contains(open))
        return out;
    while (!out.isEmpty() && used + gap + widths[open] > avail) {
        used -= widths[out.last()] + (out.size() > 1 ? gap : 0);
        out.removeLast();
    }
    out.append(open);
    return out;
}

} // namespace talq::topicorder
