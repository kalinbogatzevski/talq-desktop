#pragma once

// The icon of a folder: a line glyph of the Windows icon font, one colour, so that it never looks like a
// person's or a group's picture. Chosen by the user (folder menu > Icon), else guessed from the folder's
// name, else a plain folder. The choice stays on this computer: the folders' own file is a frozen format
// shared with TalQ for Android (core/FolderSyncLogic.h).
//
// Pure Qt-Core. Test: topic-title-test.

#include <QSettings>
#include <QString>
#include <QStringList>
#include <QVector>

namespace talq::foldericons {

struct Icon {
    const char *id;
    char16_t glyph;             // Segoe Fluent Icons and Segoe MDL2 Assets have the same ones here
    const char *name;           // for the menu (QT_TR_NOOP in the caller's context is not needed: plain words)
    const char *words;          // of a folder's name, lower case, separated by spaces: "word" at a word's start
};

inline const QVector<Icon> &all()
{
    static const QVector<Icon> icons{
        { "folder",   0xE8B7, "Folder",    "" },
        { "work",     0xE821, "Work",      "work office project job раб офис проект" },
        { "people",   0xE716, "People",    "team people group staff friend колег екип хора прият" },
        { "support",  0xE95B, "Support",   "support customer client help клиент поддръж" },
        { "home",     0xE80F, "Home",      "home family house дом семей" },
        { "heart",    0xEB51, "Heart",     "love private личн" },
        { "star",     0xE734, "Star",      "fav important vip любим важн" },
        { "globe",    0xE774, "Network",   "net noc isp internet web network мреж интернет" },
        { "repair",   0xE90F, "Tools",     "tech service install repair field техн монт серв" },
        { "code",     0xE943, "Code",      "dev code test software it програм разраб" },
        { "shop",     0xE719, "Shop",      "shop sale store продаж магаз" },
        { "card",     0xE8C7, "Payments",  "financ bill money account invoice финанс счет плащ" },
        { "school",   0xE7BE, "School",    "school study class училищ уч курс" },
        { "travel",   0xE709, "Travel",    "travel trip flight пътув екскурз почив" },
        { "sport",    0xE805, "Sport",     "sport hike run gym football спорт поход тренир футбол" },
        { "music",    0xE8D6, "Music",     "music song band музик" },
        { "games",    0xE7FC, "Games",     "game игр" },
        { "flag",     0xE7C1, "Flag",      "" },
        { "idea",     0xEA80, "Idea",      "idea иде" },
        { "calendar", 0xE787, "Calendar",  "event meeting събит срещ" },
    };
    return icons;
}

inline QString glyph(const QString &id)
{
    for (const Icon &i : all())
        if (id == QLatin1String(i.id)) return QString(QChar(i.glyph));
    return QString(QChar(all().first().glyph));
}

inline QString guess(const QString &folderName)
{
    QString plain = folderName.toLower();
    for (QChar &c : plain)
        if (!c.isLetterOrNumber()) c = QLatin1Char(' ');
    const QStringList words = plain.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const Icon &i : all())
        for (const QString &w : QString::fromUtf8(i.words).split(QLatin1Char(' '), Qt::SkipEmptyParts))
            for (const QString &have : words)
                // A very short one only as the whole word: "it" is not the start of "Italy".
                if (w.size() <= 3 ? have == w : have.startsWith(w)) return QString::fromLatin1(i.id);
    return QStringLiteral("folder");
}

inline QString key(const QString &folderId) { return QStringLiteral("FolderIcons/") + folderId; }

inline QString iconOf(const QSettings &s, const QString &folderId, const QString &folderName)
{
    const QString chosen = s.value(key(folderId)).toString();
    for (const Icon &i : all())
        if (chosen == QLatin1String(i.id)) return chosen;
    return guess(folderName);
}

} // namespace talq::foldericons
