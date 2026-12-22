#pragma once

// Where a chat's topics are shown: as a column between the chat list and the messages (the default),
// or in a bar above the messages. One choice for all chats (Settings > Appearance, and synced), and a
// chat may have its own ("Keep open" in the topic list, the pin in the column), which stays on this
// computer. Where the column does not fit, the bar shows.
//
// Pure Qt-Core. Test: topic-title-test.

#include <QSettings>
#include <QString>

#include <optional>

namespace talq::topicview {

// Where a chat's topics are: a column beside the messages, a bar above them, or under the chat in the chat list.
enum class View { Bar, Column, List };

inline QString id(View v)
{
    return v == View::Column ? QStringLiteral("column") : v == View::List ? QStringLiteral("list") : QStringLiteral("bar");
}
inline View fromId(const QString &s, View fallback = View::Column)
{
    if (s == QLatin1String("column")) return View::Column;
    if (s == QLatin1String("bar"))    return View::Bar;
    if (s == QLatin1String("list"))   return View::List;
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

// The chat list: whole, or a strip of pictures and counters, or (the default) the strip only while the
// topics of the open chat stand beside it.
enum class ListMode { Full, WithTopics, Icons };
constexpr int kListMin = 260;       // the whole list: the own picture and the buttons beside it fit
constexpr int kRailWidth = 84;      // a row's picture where the whole list has it, and room for the scrollbar

inline QString listModeKey() { return QStringLiteral("Sidebar/listMode"); }
inline QString id(ListMode m)
{
    return m == ListMode::Full ? QStringLiteral("full") : m == ListMode::Icons ? QStringLiteral("icons")
                                                                               : QStringLiteral("topics");
}
inline ListMode listMode(const QSettings &s)
{
    const QString v = s.value(listModeKey()).toString();
    if (v == QLatin1String("full"))  return ListMode::Full;
    if (v == QLatin1String("icons")) return ListMode::Icons;
    // 1.11.0 had a yes or no; only its "yes" was a choice.
    if (v.isEmpty() && s.value(QStringLiteral("Sidebar/iconsOnly"), false).toBool()) return ListMode::Icons;
    return ListMode::WithTopics;
}

// What is on screen: is the chat list the strip, and do the topics stand beside it (else they are in the
// bar)? `wantsColumn`: the chat has topics and its choice is the column. `byHand`: what the user did
// with the list since this chat was opened (Ctrl+Shift+L, the arrow), if anything.
struct Layout { bool rail; bool column; };
inline Layout layoutFor(int total, int fullListWidth, ListMode mode, std::optional<bool> byHand, bool wantsColumn,
                        int railWidth = kRailWidth)
{
    const auto fits = [&](bool rail) { return columnFits(total, rail ? railWidth : fullListWidth); };
    if (mode == ListMode::WithTopics && !byHand) {
        const bool column = wantsColumn && fits(true);
        return { column, column };
    }
    const bool rail = byHand.value_or(mode == ListMode::Icons);
    return { rail, wantsColumn && fits(rail) };
}

} // namespace talq::topicview
