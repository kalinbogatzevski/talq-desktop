#pragma once

// SettingsSyncLogic -- the pure half of settings sync (#67): the shared file's format, its reader and
// writer, the per-key "last writer wins" merge, the sidecar this computer keeps, and the Settings
// status line. Qt Core value types only: no clock, no QObject, no QSettings, no network, so every
// rule below is pinned by tests/settings_sync_logic_test.cpp without a server.
// Spec: docs/superpowers/specs/2026-12-07-settings-sync-design.md (the interop contract with TalQ
// for Android: the file and the merge must come out the same in both apps, byte for byte).
//
// WHAT IS SYNCED. Ten settings ("The keys"): theme, chat_background, list_sort, list_filter,
// message_sound, ringtone, count_muted, (since #225) call_background, the call background in
// calls, (since 1.11.1) chat_list and topic_view, (since 1.15.0) account_view, and (since 1.14.0) the added sticker sets, one key each. One hidden file in the user's OWN Nextcloud Files,
// /.talq-settings.json, next to the folders file and independent of it.
//
// THE MODEL. Each key is a scalar with its value, the wall-clock time of the change ("t", ms since
// 1970 UTC) and the id of the device that made it ("by"). Newer = larger t, then larger by. There
// is no base and no three-way merge (S4).
//
// TRAPS THIS FILE ACCOUNTS FOR
//  - A key or a value this app does not know is CARRIED, written back exactly as read (S6). An
//    older app must never drop what a newer one added.
//  - A file that cannot be read is never written over (S24): any malformed part makes the whole
//    file Unreadable, and a newer "v" makes it Newer. A known key's value outside this app's
//    vocabulary but in the token alphabet is NOT malformed: this app just cannot show it (M6).
//  - "Unset is no claim" (S8): a setting the person never picked is not written to the file.
//  - A value this app cannot show (a phone's "Follow phone" theme, a ringtone picked from a
//    phone's own list) never reaches native storage (M6): it lives in the file and the sidecar.
//  - Numbers go out as qint64, never as a parsed QJsonValue: Qt writes a double such as
//    1796637600000.0 as "1.7966376e+12", which is not the pinned byte form.

#include "core/DavSyncPolicy.h"       // classifyDav, DavOutcome
#include "core/FolderLogic.h"         // isScopeKey
#include "core/FolderSyncNotices.h"   // formatLastSynced
#include "core/FolderSyncPolicy.h"    // FolderSyncState, FolderSyncPause

#include <QByteArray>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QtGlobal>

#include <cmath>
#include <functional>
#include <initializer_list>
#include <optional>
#include <utility>

namespace talq::settingssync {

// -- the file's constants ------------------------------------------------------------------------

// The shared file, at the root of the user's WebDAV home (S3).
inline constexpr char kSettingsRemoteName[] = ".talq-settings.json";
inline constexpr int kSettingsFileVersion = 1;
// A legal v1 file is about 1 KB; the caps keep a hostile file cheap to refuse (S23).
inline constexpr qsizetype kMaxSettingsFileBytes = 65536;
inline constexpr int kMaxSettingsKeys = 64;
// "t" is 1 .. 2100-01-01 UTC inclusive.
inline constexpr qint64 kMinStampMs = 1;
inline constexpr qint64 kMaxStampMs = 4102444800000LL;
// An unknown key's number stays within what both apps read exactly (2^53 - 1).
inline constexpr qint64 kMaxWholeNumber = 9007199254740991LL;
// This computer's own sidecar format (not shared, so not pinned by the other app).
inline constexpr int kSidecarVersion = 1;

// -- values and entries --------------------------------------------------------------------------

// One value of the file: a token string, a boolean, or (unknown keys only) a whole number. A small
// tagged type rather than QVariant, whose == says true == 1 and would hide a changed type.
struct SettingValue {
    enum class Kind { Token, Bool, Number };
    Kind kind = Kind::Token;
    QString token;
    bool flag = false;
    qint64 number = 0;

    static SettingValue ofToken(const QString &t)
    {
        SettingValue v;
        v.kind = Kind::Token;
        v.token = t;
        return v;
    }
    static SettingValue ofBool(bool b)
    {
        SettingValue v;
        v.kind = Kind::Bool;
        v.flag = b;
        return v;
    }
    static SettingValue ofNumber(qint64 n)
    {
        SettingValue v;
        v.kind = Kind::Number;
        v.number = n;
        return v;
    }

    friend bool operator==(const SettingValue &a, const SettingValue &b)
    {
        if (a.kind != b.kind)
            return false;
        switch (a.kind) {
        case Kind::Token: return a.token == b.token;
        case Kind::Bool: return a.flag == b.flag;
        case Kind::Number: return a.number == b.number;
        }
        return false;
    }
    friend bool operator!=(const SettingValue &a, const SettingValue &b) { return !(a == b); }
};

// One key of the file: its value, when it was changed and by which device.
struct SettingsEntry {
    SettingValue v;
    qint64 t = 0;
    QString by;

    friend bool operator==(const SettingsEntry &a, const SettingsEntry &b)
    {
        return a.v == b.v && a.t == b.t && a.by == b.by;
    }
    friend bool operator!=(const SettingsEntry &a, const SettingsEntry &b) { return !(a == b); }
};

using EntryMap = QMap<QString, SettingsEntry>;    // key -> entry (the file's "keys")
using LocalMap = QMap<QString, SettingValue>;     // key -> native wire value; a missing key is UNSET

// -- the keys ------------------------------------------------------------------------------------

inline const QStringList &knownKeys()
{
    static const QStringList keys{
        QStringLiteral("account_view"),
        QStringLiteral("call_background"), QStringLiteral("chat_background"), QStringLiteral("chat_list"),
        QStringLiteral("count_muted"),     QStringLiteral("list_filter"),     QStringLiteral("list_sort"),
        QStringLiteral("message_sound"),   QStringLiteral("ringtone"),        QStringLiteral("theme"),
        QStringLiteral("topic_view")};
    return keys;
}

// Added sticker sets (since 1.14.0): one boolean key per set of the public collection, "stickers_<id>", true = added,
// false = removed again. One key each, so two devices that add different sets keep both. A set's id has '-' where the key
// has '_' (an id never has '_'). An older app carries them like any unknown key.
inline const QString kStickerKeyPrefix = QStringLiteral("stickers_");
// Stands in a list of owned keys for all of them; never a key itself.
inline const QString kEveryStickerKey = QStringLiteral("stickers_*");
// No more than these in the file, so they can never fill it (kMaxSettingsKeys) and stop the sync.
inline constexpr int kMaxStickerKeys = 40;

inline bool isStickerKey(const QString &key)
{
    if (!key.startsWith(kStickerKeyPrefix))
        return false;
    const QString id = key.mid(kStickerKeyPrefix.size());
    if (id.size() < 2 || id.size() > 16 || id.startsWith(QLatin1Char('_')) || id.endsWith(QLatin1Char('_')))
        return false;
    for (const QChar c : id)
        if (!((c >= QLatin1Char('a') && c <= QLatin1Char('z')) || (c >= QLatin1Char('0') && c <= QLatin1Char('9')) || c == QLatin1Char('_')))
            return false;
    return true;
}
inline QString stickerKey(const QString &setId) { return kStickerKeyPrefix + QString(setId).replace(QLatin1Char('-'), QLatin1Char('_')); }
inline QString stickerSetOf(const QString &key) { return key.mid(kStickerKeyPrefix.size()).replace(QLatin1Char('_'), QLatin1Char('-')); }

inline bool isKnownKey(const QString &key) { return knownKeys().contains(key) || isStickerKey(key); }

// count_muted and the sticker sets are booleans; the others are token strings.
inline bool isBoolKey(const QString &key) { return key == QLatin1String("count_muted") || isStickerKey(key); }

// The owned keys, with kEveryStickerKey replaced by the sticker keys found in `among`, in name order.
inline QStringList ownedAmong(const QStringList &owned, std::initializer_list<QStringList> among)
{
    if (!owned.contains(kEveryStickerKey))
        return owned;
    QStringList out = owned, sets;
    out.removeAll(kEveryStickerKey);
    for (const QStringList &keys : among)
        for (const QString &k : keys)
            if (isStickerKey(k) && !sets.contains(k))
                sets << k;
    sets.sort();
    return out + sets;
}

// The wire vocabulary of a known token key (empty for count_muted and unknown keys). Desktop's
// stored ids where desktop has the value; "system" and "custom" are values only a phone has.
inline QStringList vocabulary(const QString &key)
{
    if (key == QLatin1String("theme"))
        return {QStringLiteral("ember"), QStringLiteral("warm"), QStringLiteral("vivid"), QStringLiteral("paper"),
                QStringLiteral("system")};
    if (key == QLatin1String("chat_background"))
        return {QStringLiteral("festive"), QStringLiteral("doodles"), QStringLiteral("nature"),
                QStringLiteral("shapes"), QStringLiteral("plain")};
    // The chat list whole, as icons and counters, or icons only beside open topics; the topics of a chat in a bar or in a column
    // (core/TopicView.h; a chat's own choice is not synced). On a phone "icons" has no meaning: it
    // keeps the value for the others, as with any value it cannot show.
    if (key == QLatin1String("chat_list"))
        return {QStringLiteral("full"), QStringLiteral("topics"), QStringLiteral("icons")};
    // Where the signed-in accounts are, with two or more of them (core/Accounts.h).
    if (key == QLatin1String("account_view"))
        return {QStringLiteral("column"), QStringLiteral("menu"), QStringLiteral("list")};
    if (key == QLatin1String("topic_view"))
        return {QStringLiteral("bar"), QStringLiteral("column"), QStringLiteral("list")};
    if (key == QLatin1String("list_sort"))
        return {QStringLiteral("recent"), QStringLiteral("unread"), QStringLiteral("name")};
    if (key == QLatin1String("list_filter"))
        return {QStringLiteral("all"), QStringLiteral("unread"), QStringLiteral("favorites"),
                QStringLiteral("direct"), QStringLiteral("groups"), QStringLiteral("archived")};
    if (key == QLatin1String("message_sound"))
        return {QStringLiteral("none"), QStringLiteral("system"), QStringLiteral("chime"), QStringLiteral("pop"),
                QStringLiteral("ding"), QStringLiteral("notify"), QStringLiteral("soft"), QStringLiteral("tone"),
                QStringLiteral("custom")};
    if (key == QLatin1String("ringtone"))
        return {QStringLiteral("classic"), QStringLiteral("bright"), QStringLiteral("soft"),
                QStringLiteral("landline"), QStringLiteral("uk"), QStringLiteral("oldphone"),
                QStringLiteral("trill"), QStringLiteral("default"), QStringLiteral("none"),
                QStringLiteral("system"), QStringLiteral("custom")};
    if (key == QLatin1String("call_background"))
        return {QStringLiteral("off"),     QStringLiteral("blur"),    QStringLiteral("office"),
                QStringLiteral("home"),    QStringLiteral("abstract"), QStringLiteral("beach"),
                QStringLiteral("park"),    QStringLiteral("theater"), QStringLiteral("library"),
                QStringLiteral("space_station"), QStringLiteral("custom")};
    return {};
}

// The keys this app has a setting for (it never writes a key it has none for, S6). Desktop owns
// all of them.
inline QStringList desktopOwnedKeys() { return knownKeys() + QStringList(kEveryStickerKey); }

// Whether desktop can show a value of one of its keys: everything in the key's vocabulary but
// theme "system" (a phone's "Follow phone"), ringtone "system" (no system ringtone here) and
// "custom" (a sound picked from a phone's own list, or the user's own call background picture: the
// file never holds its address or its bytes, so NO app can show it). A token outside the vocabulary
// (a newer app's) cannot be shown either.
inline bool desktopCanShow(const QString &key, const SettingValue &v)
{
    if (isBoolKey(key))
        return v.kind == SettingValue::Kind::Bool;
    if (v.kind != SettingValue::Kind::Token)
        return false;
    if (v.token == QLatin1String("custom"))
        return false;
    if (v.token == QLatin1String("system")
        && (key == QLatin1String("theme") || key == QLatin1String("ringtone")))
        return false;
    return vocabulary(key).contains(v.token);
}

// -- call_background: the wire value <-> desktop's Talk/Backgrounds/* (amended 2026-12-12, #225) ---

// The eight bundled pictures, in the order of their file numbers: picture i is
// ":/bg/backgrounds/<i+1>_<name>.jpg" (SettingsDialog's grid, the same files as nextcloud/spreed
// v23.0.4 img/backgrounds/ and as TalQ for Android's). The wire id is the file name without its
// number and extension.
inline const QStringList &callBackgroundPictures()
{
    static const QStringList names{QStringLiteral("office"), QStringLiteral("home"),    QStringLiteral("abstract"),
                                   QStringLiteral("beach"),  QStringLiteral("park"),    QStringLiteral("theater"),
                                   QStringLiteral("library"), QStringLiteral("space_station")};
    return names;
}

// The stored virtualBackgroundUrl of a bundled picture's wire id; empty for anything else ("off",
// "blur", "custom", a newer app's token).
inline QString callBackgroundPicturePath(const QString &wireId)
{
    const qsizetype i = callBackgroundPictures().indexOf(wireId);
    if (i < 0)
        return QString();
    return QStringLiteral(":/bg/backgrounds/%1_%2.jpg").arg(i + 1).arg(wireId);
}

// The wire value of what Talk/Backgrounds/* holds, read the way CallManager::applyBackgroundSettings
// uses it. The caller passes the stored values with the same defaults CallManager reads with (type
// "blur", url empty) and calls this only when virtualBackgroundEnabled is PRESENT: an absent one is
// unset (S8), and the type's default "blur" is then no claim.
//  - enabled false: "off" (the stored type and picture stay; both apps keep them across Off);
//  - type "image": a bundled picture's url gives its name; no url at all (the grid's "(None)" tile)
//    gives "off", because CallManager then shows the camera as it is; any other url, the user's own
//    picture, gives "custom", which no other device can show;
//  - any other type: "blur" (CallManager blurs for every type but "image").
inline SettingValue callBackgroundFromStored(bool enabled, const QString &type, const QString &url)
{
    if (!enabled)
        return SettingValue::ofToken(QStringLiteral("off"));
    if (type != QLatin1String("image"))
        return SettingValue::ofToken(QStringLiteral("blur"));
    if (url.isEmpty())
        return SettingValue::ofToken(QStringLiteral("off"));
    for (const QString &name : callBackgroundPictures()) {
        if (url == callBackgroundPicturePath(name))
            return SettingValue::ofToken(name);
    }
    return SettingValue::ofToken(QStringLiteral("custom"));
}

// -- the alphabets -------------------------------------------------------------------------------

namespace detail {

inline bool isLowerOrDigitOrUnderscore(QChar c)
{
    const char16_t u = c.unicode();
    return (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9') || u == u'_';
}

} // namespace detail

// A key name: [a-z][a-z0-9_]{0,31}.
inline bool isKeyName(const QString &s)
{
    if (s.isEmpty() || s.size() > 32)
        return false;
    const char16_t first = s.at(0).unicode();
    if (first < u'a' || first > u'z')
        return false;
    for (QChar c : s) {
        if (!detail::isLowerOrDigitOrUnderscore(c))
            return false;
    }
    return true;
}

// A token value: [a-z0-9_]{1,32}.
inline bool isToken(const QString &s)
{
    if (s.isEmpty() || s.size() > 32)
        return false;
    for (QChar c : s) {
        if (!detail::isLowerOrDigitOrUnderscore(c))
            return false;
    }
    return true;
}

// A device id: exactly 16 lowercase hex digits.
inline bool isDeviceId(const QString &s)
{
    if (s.size() != 16)
        return false;
    for (QChar c : s) {
        const char16_t u = c.unicode();
        if (!((u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f')))
            return false;
    }
    return true;
}

// The device id made from 8 random bytes (the caller draws them from a cryptographic source, so this
// stays testable): 16 lowercase hex digits. Never derived from a hostname, an account or a MAC
// address (S14). Empty for any other length.
inline QString newDeviceId(const QByteArray &randomBytes)
{
    if (randomBytes.size() != 8)
        return QString();
    return QString::fromLatin1(randomBytes.toHex());
}

// -- reading the file (spec "Reading", rules 1 to 13; the first rule that fires decides) ------------

enum class FileKind {
    Absent,      // nothing, or only whitespace: nobody wrote yet (handled like a 404)
    Present,     // a readable v1 file; the entries are in FileDecode::entries
    Newer,       // "v" above 1: a newer TalQ wrote it; pause, never write
    Unreadable   // anything malformed: pause, never write
};

struct FileDecode {
    FileKind kind = FileKind::Absent;
    EntryMap entries;   // Present only
};

namespace detail {

// A JSON number that is a whole number within [lo, hi], judged on its value: 1796637600000.0 and
// 1.7966376e12 are the whole number 1796637600000, 1.5 is not whole. Every bound used here is within
// 2^53, where a double holds every whole number exactly, so the cast below loses nothing.
inline std::optional<qint64> wholeNumber(const QJsonValue &v, qint64 lo, qint64 hi)
{
    if (!v.isDouble())
        return std::nullopt;
    const double d = v.toDouble();
    if (!std::isfinite(d) || std::trunc(d) != d)
        return std::nullopt;
    if (d < static_cast<double>(lo) || d > static_cast<double>(hi))
        return std::nullopt;
    return static_cast<qint64>(d);
}

// Rule 12: the value of a key. A known key's value must be of its type (a token, or a boolean for
// count_muted and the sticker sets); an unknown key's may be a token, a boolean or a whole number within 2^53 - 1.
inline std::optional<SettingValue> readValue(const QString &key, const QJsonValue &v)
{
    if (isKnownKey(key)) {
        if (isBoolKey(key)) {
            if (!v.isBool())
                return std::nullopt;
            return SettingValue::ofBool(v.toBool());
        }
        if (!v.isString() || !isToken(v.toString()))
            return std::nullopt;
        return SettingValue::ofToken(v.toString());
    }
    if (v.isBool())
        return SettingValue::ofBool(v.toBool());
    if (v.isString()) {
        if (!isToken(v.toString()))
            return std::nullopt;
        return SettingValue::ofToken(v.toString());
    }
    if (const std::optional<qint64> n = wholeNumber(v, -kMaxWholeNumber, kMaxWholeNumber))
        return SettingValue::ofNumber(*n);
    return std::nullopt;
}

inline QJsonValue toJson(const SettingValue &v)
{
    switch (v.kind) {
    case SettingValue::Kind::Token: return QJsonValue(v.token);
    case SettingValue::Kind::Bool: return QJsonValue(v.flag);
    case SettingValue::Kind::Number: return QJsonValue(static_cast<qint64>(v.number));
    }
    return QJsonValue(v.token);
}

// An entry object with exactly "by", "t" and "v" (rules 9 to 12), or nothing.
inline std::optional<SettingsEntry> readEntry(const QString &key, const QJsonValue &value)
{
    if (!value.isObject())
        return std::nullopt;
    const QJsonObject o = value.toObject();
    if (o.size() != 3 || !o.contains(QLatin1String("by")) || !o.contains(QLatin1String("t"))
        || !o.contains(QLatin1String("v")))
        return std::nullopt;
    const QJsonValue by = o.value(QLatin1String("by"));
    if (!by.isString() || !isDeviceId(by.toString()))
        return std::nullopt;
    const std::optional<qint64> t = wholeNumber(o.value(QLatin1String("t")), kMinStampMs, kMaxStampMs);
    if (!t)
        return std::nullopt;
    const std::optional<SettingValue> v = readValue(key, o.value(QLatin1String("v")));
    if (!v)
        return std::nullopt;
    SettingsEntry e;
    e.v = *v;
    e.t = *t;
    e.by = by.toString();
    return e;
}

// Rule 4: what RFC 8259 forbids and Qt's reader lets through. Found by reading Qt 6.10's
// qjsonparser.cpp and the double conversion behind QByteArray::toDouble, not by running them (the
// test prints what the Qt it runs with does):
// - Numbers. Parser::parseNumber makes the digits before a '.' and the digits after it both
//   optional, and the conversion takes "1.", "1.e3", ".5" and "-.5". Outside a string a '.' can only
//   be part of a number, and there RFC 8259 wants a digit on each side of it. The rest RFC 8259
//   forbids in a number ("+1", "01", "1e", a lone "-", an overflow) Qt's reader refuses itself.
// - Strings. Parser::parseString takes a raw control character (U+0000 to U+001F), which RFC 8259
//   wants escaped, and scanEscapeSequence takes a backslash before ANY character, where RFC 8259 has
//   only \" \\ \/ \b \f \n \r \t and \uXXXX (Qt checks the hex digits itself). The second matters
//   for a version 1 file too: Qt reads "\warm" as "warm", which passes the theme's vocabulary.
// A byte from 0x80 up is left alone: it belongs to a UTF-8 sequence, and Qt's reader checks those.
inline bool strictWhereQtIsLax(const QByteArray &body)
{
    const auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
    const auto isJsonEscape = [](char c) {
        switch (c) {
        case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't': case 'u':
            return true;
        default:
            return false;
        }
    };
    bool inString = false;
    const qsizetype n = body.size();
    for (qsizetype i = 0; i < n; ++i) {
        const char c = body.at(i);
        if (inString) {
            if (static_cast<unsigned char>(c) < 0x20)
                return false;   // a raw control character
            if (c == '\\') {
                if (i + 1 >= n || !isJsonEscape(body.at(i + 1)))
                    return false;
                ++i;   // the escaped character is text, a quote included
            } else if (c == '"') {
                inString = false;
            }
            continue;
        }
        if (c == '"') {
            inString = true;
        } else if (c == '.') {
            if (i == 0 || !isDigit(body.at(i - 1)) || i + 1 >= n || !isDigit(body.at(i + 1)))
                return false;
        }
    }
    return true;
}

} // namespace detail

inline FileDecode decodeSettingsFile(const QByteArray &bytes)
{
    FileDecode out;
    // 1. Over the cap, judged before anything else (a huge all-whitespace body is not "absent").
    if (bytes.size() > kMaxSettingsFileBytes) {
        out.kind = FileKind::Unreadable;
        return out;
    }
    // 2. One UTF-8 byte-order mark is skipped. A second one is refused: Qt's reader skips one of its
    // own (Parser::eatBOM), so without this check desktop would read a file TalQ for Android refuses.
    QByteArray body = bytes;
    if (body.startsWith("\xEF\xBB\xBF"))
        body = body.mid(3);
    if (body.startsWith("\xEF\xBB\xBF")) {
        out.kind = FileKind::Unreadable;
        return out;
    }
    // 3. Nothing left, or only ASCII whitespace: nobody wrote yet.
    bool blank = true;
    for (char c : std::as_const(body)) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            blank = false;
            break;
        }
    }
    if (blank)
        return out;   // Absent
    out.kind = FileKind::Unreadable;   // every early return below is Unreadable unless it says so
    // 4. RFC 8259 JSON with an object at the root. Qt's reader refuses comments, trailing commas,
    // unquoted names and bad UTF-8; it keeps the last of a repeated name (the spec allows that
    // difference: neither writer repeats a name). What it would let through (a '.' without a digit on
    // each side, a raw control character or an unknown escape in a string) is refused first, before
    // the version: a newer TalQ's file is still RFC 8259 JSON.
    if (!detail::strictWhereQtIsLax(body))
        return out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    const QJsonObject root = doc.object();
    // 5. The version: a whole number, at least 1. Above 1 is a newer TalQ's file: stop here.
    if (!root.contains(QLatin1String("v")))
        return out;
    const QJsonValue vv = root.value(QLatin1String("v"));
    if (!vv.isDouble())
        return out;
    const double version = vv.toDouble();
    if (!std::isfinite(version) || std::trunc(version) != version || version < 1.0)
        return out;
    if (version > static_cast<double>(kSettingsFileVersion)) {
        out.kind = FileKind::Newer;
        return out;
    }
    // 6. Nothing at the root but "keys" and "v" (a new root member needs "v": 2).
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        if (it.key() != QLatin1String("keys") && it.key() != QLatin1String("v"))
            return out;
    }
    // 7. "keys": an object of at most 64 members.
    const QJsonValue keysValue = root.value(QLatin1String("keys"));
    if (!keysValue.isObject())
        return out;
    const QJsonObject keys = keysValue.toObject();
    if (keys.size() > kMaxSettingsKeys)
        return out;
    // 8 to 12. Every key name and every entry.
    EntryMap entries;
    for (auto it = keys.constBegin(); it != keys.constEnd(); ++it) {
        if (!isKeyName(it.key()))
            return out;
        const std::optional<SettingsEntry> e = detail::readEntry(it.key(), it.value());
        if (!e)
            return out;
        entries.insert(it.key(), *e);
    }
    // 13.
    out.kind = FileKind::Present;
    out.entries = entries;
    return out;
}

// -- a download that passed the size cap (spec "Path and transport", amended) ---------------------

// What a GET answer means once its body passed kMaxSettingsFileBytes (declared or received; the
// controller stops reading it there and keeps the status it had at that moment). The cap is the
// settings FILE's, and only a 2xx body is the file:
//  - a 2xx: the file itself is too large. fileTooLarge: Paused(RemoteUnreadable), never written over.
//  - any other known status: judged by the status alone, as if there were no body (classifyDav). A
//    proxy's or a firewall's large error page on a 503 is a retry, on a 401 it is AuthRefused, and a
//    404 is "no file yet", not a damaged file.
//  - no status known yet (0 or below): a transient retry with backoff, as TalQ for Android reads a
//    status 0. Nothing is written either way, and a pause would tell the user to delete a file that
//    may be perfectly fine.
struct OverCapAnswer {
    bool fileTooLarge = false;                               // true: Paused(RemoteUnreadable)
    talq::DavOutcome outcome = talq::DavOutcome::Transient;  // used when fileTooLarge is false
};

inline OverCapAnswer readOverCapAnswer(int httpStatus)
{
    OverCapAnswer out;
    if (httpStatus >= 200 && httpStatus < 300) {
        out.fileTooLarge = true;
        out.outcome = talq::DavOutcome::Ok;
        return out;
    }
    if (httpStatus <= 0)
        return out;   // Transient: classifyDav would call a negative status Fatal, a pause
    out.outcome = talq::classifyDav(httpStatus, /*aborted*/ false);
    return out;
}

// -- writing the file (spec "Writing": Qt's Indented layout, members in name order) ---------------

// The file for these entries, byte for byte what TalQ for Android writes for the same entries (the
// golden file pins it). QJsonObject keeps its members in name order and Indented is the pinned
// layout; every number is built from a qint64 here, never copied from a parsed value. The caller
// never sends an empty map, more than kMaxSettingsKeys entries or more than kMaxSettingsFileBytes.
inline QByteArray encodeSettingsFile(const EntryMap &entries)
{
    QJsonObject keys;
    for (auto it = entries.constBegin(); it != entries.constEnd(); ++it) {
        QJsonObject e;
        e.insert(QStringLiteral("by"), it.value().by);
        e.insert(QStringLiteral("t"), QJsonValue(static_cast<qint64>(it.value().t)));
        e.insert(QStringLiteral("v"), detail::toJson(it.value().v));
        keys.insert(it.key(), e);
    }
    QJsonObject root;
    root.insert(QStringLiteral("keys"), keys);
    root.insert(QStringLiteral("v"), QJsonValue(static_cast<qint64>(kSettingsFileVersion)));
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

// -- the sidecar (spec "Sidecar, switch and device id") -------------------------------------------

// Per owned key: the entry this computer last agreed with (the server's, or its own that it
// uploaded) and "local", the native setting's wire value at that moment (nullopt: unset).
struct SidecarEntry {
    SettingsEntry agreed;
    std::optional<SettingValue> local;

    friend bool operator==(const SidecarEntry &a, const SidecarEntry &b)
    {
        return a.agreed == b.agreed && a.local == b.local;
    }
    friend bool operator!=(const SidecarEntry &a, const SidecarEntry &b) { return !(a == b); }
};

using SidecarMap = QMap<QString, SidecarEntry>;

// Compact JSON: {"entries":{"<key>":{"by":..,"local":<value or null>,"t":..,"v":..}},"scope":..,"v":1}
inline QByteArray encodeSidecar(const SidecarMap &entries, const QString &scopeKey)
{
    QJsonObject es;
    for (auto it = entries.constBegin(); it != entries.constEnd(); ++it) {
        QJsonObject e;
        e.insert(QStringLiteral("by"), it.value().agreed.by);
        e.insert(QStringLiteral("local"),
                 it.value().local ? detail::toJson(*it.value().local) : QJsonValue(QJsonValue::Null));
        e.insert(QStringLiteral("t"), QJsonValue(static_cast<qint64>(it.value().agreed.t)));
        e.insert(QStringLiteral("v"), detail::toJson(it.value().agreed.v));
        es.insert(it.key(), e);
    }
    QJsonObject root;
    root.insert(QStringLiteral("entries"), es);
    root.insert(QStringLiteral("scope"), scopeKey);
    root.insert(QStringLiteral("v"), QJsonValue(static_cast<qint64>(kSidecarVersion)));
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

// The sidecar is derived data: anything doubtful (damaged, another version, another account's,
// a key this app does not know) reads as "none", and the next cycle is a FIRST CONTACT where the
// file wins. That is the safe direction.
inline std::optional<SidecarMap> decodeSidecar(const QByteArray &bytes, const QString &scopeKey)
{
    if (bytes.isEmpty() || bytes.size() > kMaxSettingsFileBytes || scopeKey.isEmpty())
        return std::nullopt;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return std::nullopt;
    const QJsonObject root = doc.object();
    const std::optional<qint64> version = detail::wholeNumber(root.value(QLatin1String("v")), 1, 1000);
    if (!version || *version != kSidecarVersion)
        return std::nullopt;
    if (root.value(QLatin1String("scope")).toString() != scopeKey)
        return std::nullopt;
    const QJsonValue esValue = root.value(QLatin1String("entries"));
    if (!esValue.isObject())
        return std::nullopt;
    const QJsonObject es = esValue.toObject();
    SidecarMap out;
    for (auto it = es.constBegin(); it != es.constEnd(); ++it) {
        if (!isKnownKey(it.key()) || !it.value().isObject())
            return std::nullopt;
        QJsonObject o = it.value().toObject();
        if (o.size() != 4 || !o.contains(QLatin1String("local")))
            return std::nullopt;
        const QJsonValue local = o.take(QLatin1String("local"));
        const std::optional<SettingsEntry> agreed = detail::readEntry(it.key(), o);
        if (!agreed)
            return std::nullopt;
        SidecarEntry e;
        e.agreed = *agreed;
        if (!local.isNull()) {
            const std::optional<SettingValue> lv = detail::readValue(it.key(), local);
            if (!lv)
                return std::nullopt;
            e.local = *lv;
        }
        out.insert(it.key(), e);
    }
    return out;
}

// -- the merge (spec "Merge", M1 to M9) ------------------------------------------------------------

using CanShow = std::function<bool(const QString &key, const SettingValue &value)>;

// "Order": A is newer than B when A.t > B.t, or the same t and A.by > B.by. The same t and by is the
// same write.
inline bool isNewer(const SettingsEntry &a, const SettingsEntry &b)
{
    return a.t > b.t || (a.t == b.t && a.by > b.by);
}

// M1, this computer's claim per owned key, computed ONCE per cycle (at the snapshot) and kept through
// every re-GET of that cycle:
//  - unset (no local value): no claim;
//  - the local value is the one recorded at the last agreement: the claim is that agreement's entry
//    (nothing changed here, and a value kept from the server stays the server's);
//  - otherwise a change not yet stamped: this device, at max(the time of the change, or now; the
//    agreed t + 1). The "+ 1" makes a change made after seeing a value beat that value even on a
//    computer whose clock is behind (V6).
inline EntryMap localClaims(const std::optional<SidecarMap> &sidecar, const QStringList &owned,
                            const LocalMap &local, const QMap<QString, qint64> &changedAt,
                            const QString &deviceId, qint64 nowMs)
{
    EntryMap claims;
    for (const QString &k : ownedAmong(owned, {local.keys()})) {
        const auto cit = local.constFind(k);
        if (cit == local.constEnd())
            continue;
        const SettingValue &c = cit.value();
        std::optional<SidecarEntry> e;
        if (sidecar) {
            const auto eit = sidecar->constFind(k);
            if (eit != sidecar->constEnd())
                e = eit.value();
        }
        if (e && e->local && *e->local == c) {
            claims.insert(k, e->agreed);
            continue;
        }
        const qint64 when = changedAt.contains(k) ? changedAt.value(k) : nowMs;
        const qint64 afterAgreed = (e ? e->agreed.t : 0) + 1;
        SettingsEntry claim;
        claim.v = c;
        claim.t = qBound(kMinStampMs, qMax(when, afterAgreed), kMaxStampMs);
        claim.by = deviceId;
        claims.insert(k, claim);
    }
    return claims;
}

struct MergeOutcome {
    EntryMap output;      // the entries to have on the server
    bool upload = false;  // M4: the output differs from what the server holds
    LocalMap apply;       // M5: values to apply natively (all of them showable here)
    SidecarMap sidecar;   // the new sidecar entries of the owned keys (before any hold, M8)
};

// M2 to M7 and M9. The remote is nullopt when the file is absent (404) or zero bytes; firstContact
// is true when there is no sidecar; the claims come from localClaims. Keys this app does not own
// (unknown keys) go out exactly as read.
inline MergeOutcome mergeSettings(const std::optional<EntryMap> &remote, bool firstContact,
                                  const QStringList &ownedKeys, const LocalMap &local, const EntryMap &claims,
                                  const CanShow &canShow)
{
    MergeOutcome out;
    const QStringList owned = ownedAmong(ownedKeys, {remote ? remote->keys() : QStringList(), claims.keys()});
    int stickerKeys = 0;   // in the file already; a new one only while there is room
    if (remote)
        for (auto it = remote->constBegin(); it != remote->constEnd(); ++it)
            stickerKeys += isStickerKey(it.key());
    const QSet<QString> ownedSet(owned.cbegin(), owned.cend());
    if (remote) {
        for (auto it = remote->constBegin(); it != remote->constEnd(); ++it) {
            if (!ownedSet.contains(it.key()))
                out.output.insert(it.key(), it.value());   // carried, unchanged (S6, M4)
        }
    }
    for (const QString &k : owned) {
        std::optional<SettingsEntry> r;
        if (remote) {
            const auto rit = remote->constFind(k);
            if (rit != remote->constEnd())
                r = rit.value();
        }
        std::optional<SettingsEntry> claim;
        {
            const auto cit = claims.constFind(k);
            if (cit != claims.constEnd())
                claim = cit.value();
        }
        std::optional<SettingValue> c;
        {
            const auto lit = local.constFind(k);
            if (lit != local.constEnd())
                c = lit.value();
        }

        bool remoteWins = false;
        bool claimWins = false;
        if (firstContact) {
            // M2: the file wins for every key it has; a key it lacks takes this app's value (S10).
            remoteWins = r.has_value();
            claimWins = !r && claim;
        } else if (!claim) {
            remoteWins = r.has_value();   // M3, no claim
        } else if (!r) {
            claimWins = true;             // M3 / M9: the file lacks it (or is gone): the claim
        } else if (isNewer(*claim, *r)) {
            claimWins = true;
        } else {
            remoteWins = true;            // newer, or the same write: the remote one is taken
        }
        if (claimWins && !r && isStickerKey(k) && ++stickerKeys > kMaxStickerKeys)
            claimWins = false;

        if (remoteWins) {
            out.output.insert(k, *r);
            SidecarEntry e;
            e.agreed = *r;
            if (canShow && canShow(k, r->v)) {
                // M5 (M5b: an unset setting counts as different, so it ends up STORED).
                if (!c || *c != r->v)
                    out.apply.insert(k, r->v);
                e.local = r->v;
            } else {
                // M6: keep this app's own setting and record it, so it is not read as a change and
                // never written over the server's value until the user changes it here.
                e.local = c;
            }
            out.sidecar.insert(k, e);
        } else if (claimWins) {
            out.output.insert(k, *claim);   // M7
            SidecarEntry e;
            e.agreed = *claim;
            e.local = c;
            out.sidecar.insert(k, e);
        }
    }
    // M4: upload when the output differs from the remote map, or the remote is absent / zero bytes
    // and there is something to say. Decided on the decoded maps, never on bytes.
    out.upload = remote ? (out.output != *remote) : !out.output.isEmpty();
    return out;
}

namespace detail {

inline std::optional<SettingValue> localValue(const LocalMap &m, const QString &key)
{
    const auto it = m.constFind(key);
    if (it == m.constEnd())
        return std::nullopt;
    return it.value();
}

} // namespace detail

// M8, judged at the re-read of the stored value just before an apply of `wanted`:
//  - it already IS `wanted` (another install of TalQ on this PC applied it meanwhile; they share the
//    store, S21): not held. It counts as applied (E = R, local = R.v), and applying it again stores
//    nothing new but brings this window up to date;
//  - it moved since the snapshot (the user changed it during the cycle): HELD, never overwritten;
//  - otherwise it is applied.
inline bool applyHeld(const std::optional<SettingValue> &atSnapshot, const std::optional<SettingValue> &storedNow,
                      const SettingValue &wanted)
{
    if (storedNow && *storedNow == wanted)
        return false;
    return storedNow != atSnapshot;
}

// M8 and step 7: the sidecar to write at the end of a cycle. It starts from the sidecar stored NOW,
// re-read just before writing (another install of TalQ on this PC shares it and may have recorded a
// newer agreement meanwhile), and replaces only the keys this cycle CHANGED: a key whose record is
// the same as at the snapshot is left as stored (putting the snapshot's back could undo the other
// install's newer record, and the next cycle would then read a value the server sent as a change
// made here), unless the stored sidecar lost it. A changed key the merge has no entry for is removed.
// With one install the stored sidecar is the snapshot's, so this is the merge's entries as before.
// A HELD key (its apply did not happen this cycle) is judged by its stored value now:
//  (a) still the snapshot's (the apply did not land, or a call held it: not the user's doing): the
//      file's entry R is recorded with local = the snapshot's value (nullopt when unset), whether or
//      not an old entry existed. The next cycle finds nothing changed here, takes R again and tries
//      the apply again; it never pushes this app's unchanged value over the file (at a first contact
//      that would break "the file wins").
//  (b) moved since the snapshot (the user changed it during the cycle): not decided here, so the
//      stored entry stays (the old one, or none). The next cycle sees the user's change and stamps
//      it (M1).
inline SidecarMap sidecarToRecord(const std::optional<SidecarMap> &storedNow,
                                  const std::optional<SidecarMap> &sidecarAtSnapshot, const QStringList &owned,
                                  const SidecarMap &merged, const QSet<QString> &held, const LocalMap &snapshot,
                                  const LocalMap &storedValues)
{
    SidecarMap out = storedNow ? *storedNow : SidecarMap();
    for (const QString &k : ownedAmong(owned, {merged.keys(), sidecarAtSnapshot ? sidecarAtSnapshot->keys() : QStringList()})) {
        std::optional<SidecarEntry> mine;   // this cycle's record of k; none: no entry
        const auto mit = merged.constFind(k);
        if (mit != merged.constEnd())
            mine = mit.value();
        if (held.contains(k)) {
            const std::optional<SettingValue> atSnapshot = detail::localValue(snapshot, k);
            if (detail::localValue(storedValues, k) != atSnapshot)
                continue;   // (b): left as stored
            if (mine)
                mine->local = atSnapshot;   // (a): a held key always has an entry (it had an apply)
        }
        std::optional<SidecarEntry> before;
        if (sidecarAtSnapshot) {
            const auto bit = sidecarAtSnapshot->constFind(k);
            if (bit != sidecarAtSnapshot->constEnd())
                before = bit.value();
        }
        if (mine == before && (!mine || out.contains(k)))
            continue;   // unchanged by this cycle: the stored record stays
        if (mine)
            out.insert(k, *mine);
        else
            out.remove(k);
    }
    return out;
}

// "Pending" is derived, never stored: no sidecar yet, or an owned key set here whose value is not
// the one recorded at the last agreement.
inline bool pushPending(const std::optional<SidecarMap> &sidecar, const QStringList &owned, const LocalMap &local)
{
    if (!sidecar)
        return true;
    for (const QString &k : ownedAmong(owned, {local.keys()})) {
        const auto lit = local.constFind(k);
        if (lit == local.constEnd())
            continue;
        const auto eit = sidecar->constFind(k);
        if (eit == sidecar->constEnd() || !eit.value().local || *eit.value().local != lit.value())
            return true;
    }
    return false;
}

// "A nudge is ignored when the key's current wire value equals the sidecar's local for it": that
// covers this app's own applies and a pick of the value already shown. With no sidecar every nudge
// counts (the first contact has not happened yet).
inline bool nudgeCounts(const std::optional<SidecarMap> &sidecar, const QString &key,
                        const std::optional<SettingValue> &current)
{
    if (!sidecar)
        return true;
    std::optional<SettingValue> recorded;
    const auto eit = sidecar->constFind(key);
    if (eit != sidecar->constEnd())
        recorded = eit.value().local;
    return recorded != current;
}

// -- the QSettings keys (S21: the shared store QSettings("TalQ", "TalQ")) ----------------------------

// The switch, per account. Empty for anything that is not a scope key, so nothing is read or written
// under a malformed name.
inline QString enabledKey(const QString &scopeKey)
{
    if (!isScopeKey(scopeKey))
        return QString();
    return QStringLiteral("SettingsSync/") + scopeKey + QStringLiteral("/enabled");
}

inline QString sidecarKey(const QString &scopeKey)
{
    if (!isScopeKey(scopeKey))
        return QString();
    return QStringLiteral("SettingsSync/") + scopeKey + QStringLiteral("/sidecar");
}

// One per account scope, next to that account's sidecar and forgotten with it (sign-out, the switch
// going off, an account change). Never one per store: every install of TalQ on the PC shares the
// store and may be signed in to another account, and an id that reached two accounts' files would
// link them. A fresh id after a forget is harmless: with no sidecar the next cycle is a first
// contact where the file wins, and "by" is only ever compared entry to entry (Order).
inline QString deviceIdKey(const QString &scopeKey)
{
    if (!isScopeKey(scopeKey))
        return QString();
    return QStringLiteral("SettingsSync/") + scopeKey + QStringLiteral("/deviceId");
}

// -- the Settings status line (spec "Settings row") -----------------------------------------------

// Source strings: MainWindow wraps them in tr(). lastSyncedMs and nowMs are WALL clock, display
// only. Off is the empty string.
inline QString statusLine(FolderSyncState state, FolderSyncPause pause, qint64 lastSyncedMs, qint64 nowMs,
                          bool accountNotReady)
{
    switch (state) {
    case FolderSyncState::Off:
        return QString();
    case FolderSyncState::SettingUp:
    case FolderSyncState::Syncing:
        return QString::fromUtf8(QT_TRANSLATE_NOOP("MainWindow", "Syncing..."));
    case FolderSyncState::Idle:
        if (lastSyncedMs <= 0)
            return QString::fromUtf8(QT_TRANSLATE_NOOP("MainWindow", "Not synced yet."));
        return QStringLiteral("Last synced: ")
               + formatLastSynced(QDateTime::fromMSecsSinceEpoch(lastSyncedMs), QDateTime::fromMSecsSinceEpoch(nowMs));
    case FolderSyncState::Waiting:
        if (accountNotReady)
            return QString::fromUtf8(QT_TRANSLATE_NOOP("MainWindow", "Waiting for your account."));
        return QString::fromUtf8(
            QT_TRANSLATE_NOOP("MainWindow", "Could not reach your Nextcloud Files. Trying again soon."));
    case FolderSyncState::Paused:
        switch (pause) {
        case FolderSyncPause::AuthRefused:
            return QString::fromUtf8(QT_TRANSLATE_NOOP(
                "MainWindow", "Nextcloud no longer accepts the saved sign-in. Sign in again to resume."));
        case FolderSyncPause::RemoteNewer:
            return QString::fromUtf8(QT_TRANSLATE_NOOP(
                "MainWindow",
                "The settings file was written by a newer TalQ. Update TalQ on this computer to keep syncing."));
        case FolderSyncPause::RemoteUnreadable:
            return QString::fromUtf8(QT_TRANSLATE_NOOP(
                "MainWindow",
                "The settings file in your Files looks damaged. To start again, turn this off on every "
                "device, then delete .talq-settings.json in your Files."));
        case FolderSyncPause::ServerSizeLimit:
            return QString::fromUtf8(
                QT_TRANSLATE_NOOP("MainWindow", "Your Nextcloud refused the settings file as too large."));
        case FolderSyncPause::TooLarge:
            return QString::fromUtf8(QT_TRANSLATE_NOOP(
                "MainWindow", "The settings file has too many entries to add this computer's settings."));
        case FolderSyncPause::ServerUnsupported:
            return QString::fromUtf8(QT_TRANSLATE_NOOP(
                "MainWindow", "Your Nextcloud does not save the settings file safely, so syncing stopped."));
        case FolderSyncPause::QuotaFull:
            return QString::fromUtf8(
                QT_TRANSLATE_NOOP("MainWindow", "Your Nextcloud storage is full. Trying again later."));
        case FolderSyncPause::Fatal:
        case FolderSyncPause::StoreUnavailable:   // never raised by settings sync
        case FolderSyncPause::RemoteShrank:       // never raised by settings sync
        case FolderSyncPause::None:
            break;
        }
        return QString::fromUtf8(QT_TRANSLATE_NOOP(
            "MainWindow",
            "Syncing stopped after an unexpected answer from your Nextcloud. Press Sync now to try again."));
    }
    return QString();
}

// The line beside the switch after the first cycle following a toggle met 401/403 (the switch went
// back off).
inline QString switchRefusedText()
{
    return QString::fromUtf8(
        QT_TRANSLATE_NOOP("MainWindow", "Not turned on: Nextcloud no longer accepts the saved sign-in."));
}

} // namespace talq::settingssync
