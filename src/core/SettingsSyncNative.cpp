#include "SettingsSyncNative.h"

#include <QSettings>
#include <QStringList>

namespace talq::settingssync {

namespace {

// The order IS the stored number: SidebarPainter::SortMode 0, 1, 2 and FilterMode 0 .. 5.
const QStringList &sortTokens()
{
    static const QStringList t{QStringLiteral("recent"), QStringLiteral("unread"), QStringLiteral("name")};
    return t;
}

const QStringList &filterTokens()
{
    static const QStringList t{QStringLiteral("all"),    QStringLiteral("unread"), QStringLiteral("favorites"),
                               QStringLiteral("direct"), QStringLiteral("groups"), QStringLiteral("archived")};
    return t;
}

// A stored string id: itself when desktop has it, else what desktop falls back to.
std::optional<SettingValue> storedId(QSettings &s, const QString &path, const QStringList &known,
                                     const QString &fallback)
{
    if (!s.contains(path))
        return std::nullopt;
    const QString id = s.value(path).toString();
    return SettingValue::ofToken(known.contains(id) ? id : fallback);
}

// A stored sidebar number: its token when in range, else the first token (what MainWindow clamps to).
std::optional<SettingValue> storedMode(QSettings &s, const QString &path, const QStringList &tokens)
{
    if (!s.contains(path))
        return std::nullopt;
    bool ok = false;
    const int n = s.value(path).toInt(&ok);
    if (!ok || n < 0 || n >= tokens.size())
        return SettingValue::ofToken(tokens.first());
    return SettingValue::ofToken(tokens.at(n));
}

} // namespace

std::optional<SettingValue> readNativeKey(QSettings &s, const QString &key)
{
    if (key == QLatin1String("theme")) {
        // PainterTheme::themeId's four; "system" is a phone's and never stored here.
        static const QStringList themes{QStringLiteral("ember"), QStringLiteral("warm"), QStringLiteral("vivid"),
                                        QStringLiteral("paper")};
        return storedId(s, QStringLiteral("Theme/theme"), themes, QStringLiteral("vivid"));
    }
    if (key == QLatin1String("chat_background")) {
        // ChatPattern::settingsKey() and ChatPattern::id(); an unknown id gives the default, Festive.
        return storedId(s, QStringLiteral("Appearance/chatPattern"), vocabulary(key), QStringLiteral("festive"));
    }
    if (key == QLatin1String("chat_list")) {
        // 1.11.0 stored a yes or no; only its "yes" was a choice (core/TopicView.h).
        if (!s.contains(QStringLiteral("Sidebar/listMode")))
            return s.value(QStringLiteral("Sidebar/iconsOnly"), false).toBool()
                ? std::optional(SettingValue::ofToken(QStringLiteral("icons"))) : std::nullopt;
        return storedId(s, QStringLiteral("Sidebar/listMode"), vocabulary(key), QStringLiteral("topics"));
    }
    if (key == QLatin1String("account_view"))
        return storedId(s, QStringLiteral("Accounts/view"), vocabulary(key), QStringLiteral("column"));
    if (key == QLatin1String("topic_view"))
        return storedId(s, QStringLiteral("Topics/view"), vocabulary(key), QStringLiteral("column"));
    if (key == QLatin1String("list_sort"))
        return storedMode(s, QStringLiteral("Sidebar/sortMode"), sortTokens());
    if (key == QLatin1String("list_filter"))
        return storedMode(s, QStringLiteral("Sidebar/filterMode"), filterTokens());
    if (key == QLatin1String("message_sound")) {
        // NotificationManager's none / system / bundled tones; it rewrites an unknown id to chime.
        static const QStringList sounds{QStringLiteral("none"),  QStringLiteral("system"), QStringLiteral("chime"),
                                        QStringLiteral("pop"),   QStringLiteral("ding"),   QStringLiteral("notify"),
                                        QStringLiteral("soft"),  QStringLiteral("tone")};
        const std::optional<SettingValue> v =
            storedId(s, QStringLiteral("Notifications/soundId"), sounds, QStringLiteral("chime"));
        // NotificationManager stores chime at its first start, which nobody picked. So a stored chime is
        // a choice only with the marker NotificationManager::setSoundId writes (the Settings combo, the
        // tray's Sound menu, a synced apply); without it the sound was never picked here: unset, no
        // claim (S8), as on an install from before the marker. Any other stored sound was picked: the
        // first start stores only chime.
        if (v && v->token == QLatin1String("chime")
            && !s.value(QStringLiteral("Notifications/soundPicked"), false).toBool())
            return std::nullopt;
        return v;
    }
    if (key == QLatin1String("ringtone")) {
        // CallManager::ringtones(); the Settings combo shows Classic bell for an unknown id.
        static const QStringList rings{QStringLiteral("classic"), QStringLiteral("bright"), QStringLiteral("soft"),
                                       QStringLiteral("landline"), QStringLiteral("uk"), QStringLiteral("oldphone"),
                                       QStringLiteral("trill"), QStringLiteral("default"), QStringLiteral("none")};
        return storedId(s, QStringLiteral("Calls/incomingRingtone"), rings, QStringLiteral("classic"));
    }
    if (key == QLatin1String("call_background")) {
        // Talk/Backgrounds/*, as CallManager::applyBackgroundSettings reads it. Unset while
        // virtualBackgroundEnabled is absent: the type's default "blur" is no claim (S8).
        const QString enabledPath = QStringLiteral("Talk/Backgrounds/virtualBackgroundEnabled");
        if (!s.contains(enabledPath))
            return std::nullopt;
        return callBackgroundFromStored(
            s.value(enabledPath).toBool(),
            s.value(QStringLiteral("Talk/Backgrounds/virtualBackgroundType"), QStringLiteral("blur")).toString(),
            s.value(QStringLiteral("Talk/Backgrounds/virtualBackgroundUrl"), QString()).toString());
    }
    if (key == QLatin1String("count_muted")) {
        const QString path = QStringLiteral("Notifications/countMuted");
        if (!s.contains(path))
            return std::nullopt;
        return SettingValue::ofBool(s.value(path).toBool());
    }
    if (isStickerKey(key)) {
        // Neither added nor removed here: unset, no claim (S8).
        const QString set = stickerSetOf(key);
        if (s.value(QStringLiteral("Stickers/added")).toStringList().contains(set))
            return SettingValue::ofBool(true);
        if (s.value(QStringLiteral("Stickers/removed")).toStringList().contains(set))
            return SettingValue::ofBool(false);
    }
    return std::nullopt;
}

LocalMap readNative(QSettings &s)
{
    LocalMap out;
    for (const QString &key : knownKeys()) {
        if (const std::optional<SettingValue> v = readNativeKey(s, key))
            out.insert(key, *v);
    }
    for (const QString &set : s.value(QStringLiteral("Stickers/removed")).toStringList())
        if (isStickerKey(stickerKey(set)))
            out.insert(stickerKey(set), SettingValue::ofBool(false));
    for (const QString &set : s.value(QStringLiteral("Stickers/added")).toStringList())
        if (isStickerKey(stickerKey(set)))
            out.insert(stickerKey(set), SettingValue::ofBool(true));
    return out;
}

bool storeCallBackground(QSettings &s, const QString &token)
{
    const QString group = QStringLiteral("Talk/Backgrounds/");
    if (token == QLatin1String("off")) {
        // Off keeps the stored type and picture, as the Settings combo's Off and the call window's
        // Off do, so turning it on again (here or from another device) brings back the same mode.
        s.setValue(group + QStringLiteral("virtualBackgroundEnabled"), false);
        return true;
    }
    if (token == QLatin1String("blur")) {
        s.setValue(group + QStringLiteral("virtualBackgroundType"), QStringLiteral("blur"));
        s.setValue(group + QStringLiteral("virtualBackgroundEnabled"), true);
        return true;
    }
    const QString path = callBackgroundPicturePath(token);
    if (path.isEmpty())
        return false;   // "custom" or a token desktop does not have: never stored (M6)
    // The picture before the switch, so no reader ever sees "on, image" with the old picture.
    s.setValue(group + QStringLiteral("virtualBackgroundUrl"), path);
    s.setValue(group + QStringLiteral("virtualBackgroundType"), QStringLiteral("image"));
    s.setValue(group + QStringLiteral("virtualBackgroundEnabled"), true);
    return true;
}

int sortModeFromWire(const QString &token)
{
    return static_cast<int>(sortTokens().indexOf(token));
}

int filterModeFromWire(const QString &token)
{
    return static_cast<int>(filterTokens().indexOf(token));
}

} // namespace talq::settingssync
