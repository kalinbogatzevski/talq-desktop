#pragma once

// Where a chat's topics are shown: in a bar above the messages, or as a column beside them.
// One choice for all chats (Settings > General), and a chat may have its own ("Keep open" in the
// topic list, the pin in the column). Both stay on this computer: what fits a wide screen here does
// not fit the phone.
//
// Pure Qt-Core. Test: topic-title-test.

#include <QSettings>
#include <QString>

namespace talq::topicview {

enum class View { Bar, Column };

inline QString id(View v) { return v == View::Column ? QStringLiteral("column") : QStringLiteral("bar"); }
inline View fromId(const QString &s, View fallback = View::Bar)
{
    if (s == QLatin1String("column")) return View::Column;
    if (s == QLatin1String("bar"))    return View::Bar;
    return fallback;
}

inline QString defaultKey() { return QStringLiteral("Topics/view"); }
inline QString chatKey(const QString &token) { return QStringLiteral("Topics/viewFor/") + token; }

inline View defaultView(const QSettings &s) { return fromId(s.value(defaultKey()).toString()); }
inline View viewFor(const QSettings &s, const QString &token)
{
    return token.isEmpty() ? defaultView(s)
                           : fromId(s.value(chatKey(token)).toString(), defaultView(s));
}

// The chat's own choice. The same as the choice for all chats is no choice of its own: it is removed,
// so the chat follows when that one changes later.
inline void setViewFor(QSettings &s, const QString &token, View v)
{
    if (token.isEmpty()) return;
    if (v == defaultView(s)) s.remove(chatKey(token));
    else                     s.setValue(chatKey(token), id(v));
}

// Widths, in device-independent pixels.
constexpr int kColumnMin = 210;
constexpr int kColumnDefault = 270;
constexpr int kColumnMax = 420;
constexpr int kChatMin = 440;     // the messages never get less than this because of the column

// Does the column fit beside a chat list of `listWidth` in a window of `total`?
inline bool columnFits(int total, int listWidth) { return total - listWidth - kColumnMin >= kChatMin; }
// The column's width there: what was chosen, less when the messages would get too narrow.
inline int columnWidth(int total, int listWidth, int wanted)
{
    return qBound(kColumnMin, qMin(wanted, total - listWidth - kChatMin), kColumnMax);
}

// The chat list as a strip of pictures and counters.
inline QString railKey() { return QStringLiteral("Sidebar/iconsOnly"); }
constexpr int kRailWidth = 60;

} // namespace talq::topicview
