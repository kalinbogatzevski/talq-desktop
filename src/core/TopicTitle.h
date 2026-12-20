#pragma once

// A topic's icon. Talk has no icon field for a topic, only a title, so TalQ takes an emoji the title
// STARTS with as the topic's icon and draws the rest as its name. Every other client shows the same
// emoji in the name, so nothing is lost there and nothing is stored anywhere else.
//
// Only a leading emoji counts ("Parking 🅿" stays a plain name), and a title that is nothing but an
// emoji keeps it as its name too, so a topic never shows without one.
//
// Pure Qt-Core. Test: topic-title-test.

#include "core/EmojiClusterLogic.h"

#include <QString>
#include <QTextBoundaryFinder>

namespace talq {

struct TopicTitle {
    QString icon;   // the leading emoji, or empty
    QString name;   // the title without it
};

inline TopicTitle splitTopicTitle(const QString &title)
{
    const QString t = title.trimmed();
    if (t.isEmpty())
        return {};
    QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, t);
    const qsizetype end = finder.toNextBoundary();
    if (end <= 0)
        return { QString(), t };
    const QString first = t.left(end);
    // EmojiClusterLogic's ranges leave out the enclosed letters, among them the parking sign (U+1F17F);
    // with U+FE0F after it, the writer asked for the picture.
    const bool asked = first.size() > 1 && first.contains(QChar(0xFE0F))
                       && !first.at(0).isDigit() && first.at(0) != QLatin1Char('#')
                       && first.at(0) != QLatin1Char('*');
    if (!emoji::isEmojiCluster(first) && !asked)
        return { QString(), t };
    const QString rest = t.mid(end).trimmed();
    return { first, rest.isEmpty() ? t : rest };
}

// One line for the places that show a topic as text (a chip, the header, the composer's hint): its
// icon and name, or "#" and the name.
inline QString topicLabel(const QString &title)
{
    const TopicTitle t = splitTopicTitle(title);
    if (t.icon.isEmpty())
        return QStringLiteral("#  ") + t.name;
    return t.name == t.icon ? t.name : t.icon + QStringLiteral("  ") + t.name;
}

} // namespace talq
