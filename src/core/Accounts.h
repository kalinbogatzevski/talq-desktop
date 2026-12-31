#pragma once

// The accounts signed in on this computer. Each has a slot, a short name its sign-in data and files are kept
// under. The first account has the EMPTY slot, which is everything exactly where TalQ kept it before there
// could be more than one (auth/..., the same Credential Manager entry, the files directly in the data folder):
// nothing is moved, and an older TalQ still finds it.
//
// What is kept by a room's token: the tokens are random and belong to one server, but two accounts can be on it, in the
// same chat. So the saved messages and the topics' seen points have the slot in front (MessageCache, ThreadListModel);
// a chat's looks (its topics' view) are the same for both. What is kept by accountScopeKey (folders, a chat's sound, calls) has its own key already.
//
// Pure Qt-Core. Test: accounts-test.

#include "core/FolderLogic.h"
#include "core/InstanceProfile.h"

#include <QDir>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVector>

namespace talq::accounts {

constexpr int kMax = 5;

struct Account {
    QString slot;
    QString serverUrl;
    QString loginName;
    QString userId;        // empty until the server has said who it is
    QString displayName;
    QString serverName;    // what the server calls itself ("Office"); empty until it has said so
};

// The slot becomes a folder's name: nothing but what newSlot() makes is accepted.
inline bool isSlot(const QString &slot)
{
    static const QRegularExpression re(QStringLiteral("\\A[0-9a-f]{8}\\z"));
    return slot.isEmpty() || re.match(slot).hasMatch();
}

inline QString key(const QString &slot, const char *name)
{
    return (slot.isEmpty() ? QStringLiteral("auth/") : QStringLiteral("accounts/") + slot + QLatin1Char('/'))
         + QLatin1String(name);
}

inline QString slotsKey() { return QStringLiteral("accounts/slots"); }
inline QString activeKey() { return QStringLiteral("accounts/active"); }

inline Account read(const QSettings &s, const QString &slot)
{
    return { slot, s.value(key(slot, "serverUrl")).toString(), s.value(key(slot, "user")).toString(),
             s.value(key(slot, "userId")).toString(), s.value(key(slot, "displayName")).toString(),
             s.value(key(slot, "serverName")).toString() };
}

inline bool isSignedIn(const QSettings &s, const QString &slot)
{
    const Account a = read(s, slot);
    return !a.serverUrl.isEmpty() && !a.loginName.isEmpty();
}

// Every account, the first one first, the others in the order they were added.
inline QVector<Account> list(const QSettings &s)
{
    QVector<Account> out;
    if (isSignedIn(s, QString()))
        out.append(read(s, QString()));
    for (const QString &slot : s.value(slotsKey()).toStringList()) {
        if (!slot.isEmpty() && isSlot(slot) && isSignedIn(s, slot))
            out.append(read(s, slot));
    }
    return out;
}

// The account on screen when TalQ was last used; the first one there is when that one is gone.
inline QString active(const QSettings &s)
{
    const QString slot = s.value(activeKey()).toString();
    if (isSlot(slot) && isSignedIn(s, slot))
        return slot;
    const QVector<Account> all = list(s);
    return all.isEmpty() ? QString() : all.first().slot;
}

inline void setActive(QSettings &s, const QString &slot)
{
    if (slot.isEmpty()) s.remove(activeKey());
    else                s.setValue(activeKey(), slot);
}

// Where the next account goes: the first place when nobody has it.
inline QString newSlot(const QSettings &s)
{
    if (!isSignedIn(s, QString()))
        return {};
    const QStringList used = s.value(slotsKey()).toStringList();
    QString slot;
    do {
        slot = QStringLiteral("%1").arg(QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'));
    } while (used.contains(slot));
    return slot;
}

inline void save(QSettings &s, const Account &a)
{
    if (!isSlot(a.slot))
        return;
    s.setValue(key(a.slot, "serverUrl"), a.serverUrl);
    s.setValue(key(a.slot, "user"), a.loginName);
    if (a.slot.isEmpty())
        return;
    QStringList slots_ = s.value(slotsKey()).toStringList();
    if (!slots_.contains(a.slot))
        s.setValue(slotsKey(), slots_ << a.slot);
}

inline void saveIdentity(QSettings &s, const QString &slot, const QString &userId, const QString &displayName)
{
    s.setValue(key(slot, "userId"), userId);
    s.setValue(key(slot, "displayName"), displayName);
}

inline void saveServerName(QSettings &s, const QString &slot, const QString &name)
{
    s.setValue(key(slot, "serverName"), name.simplified().left(40));
}

// Its address as short as it stays its own: with the port and the folder where it has them.
inline QString host(const Account &a)
{
    const QUrl url(a.serverUrl);
    QString path = url.path();
    while (path.endsWith(QLatin1Char('/'))) path.chop(1);
    return url.host() + (url.port() > 0 ? QLatin1Char(':') + QString::number(url.port()) : QString()) + path;
}
inline QString person(const Account &a) { return a.displayName.isEmpty() ? a.loginName : a.displayName; }

inline bool sharesServer(const Account &a, const QVector<Account> &all)
{
    int same = 0;
    for (const Account &b : all) same += host(b) == host(a);
    return same > 1;
}

// The server's own name, or its address while it has none that tells it from the others.
inline QString title(const Account &a, const QVector<Account> &all)
{
    if (a.serverName.isEmpty() || a.serverName.compare(QLatin1String("Nextcloud"), Qt::CaseInsensitive) == 0)
        return host(a);
    for (const Account &b : all) {
        if (host(b) != host(a) && b.serverName.compare(a.serverName, Qt::CaseInsensitive) == 0)
            return host(a);
    }
    return a.serverName;
}

// How an account is called where its messages show up beside another's: its server, and the person too when
// two of the accounts are on that server.
inline QString shortName(const Account &a, const QVector<Account> &all)
{
    return sharesServer(a, all) ? person(a) + QStringLiteral(", ") + title(a, all) : title(a, all);
}

// One letter for the account's mark, two where another account has the same one: of the server's name, or of
// the person's when two of the accounts are on that server.
inline QString letters(const Account &a, const QVector<Account> &all)
{
    const auto word = [&all](const Account &x) {
        QString w = sharesServer(x, all) ? person(x) : title(x, all);
        if (w == host(x)) {
            // "cloud.office.example" is told from the others by "office".
            static const QStringList common{ QStringLiteral("cloud"), QStringLiteral("nc"), QStringLiteral("nextcloud"),
                                             QStringLiteral("talk"), QStringLiteral("www") };
            const qsizetype dot = w.indexOf(QLatin1Char('.'));
            if (dot > 0 && w.indexOf(QLatin1Char('.'), dot + 1) > 0 && common.contains(w.left(dot)))
                w = w.mid(dot + 1);
        }
        QString out;
        for (const QChar c : w)
            if (c.isLetterOrNumber()) out += c;
        return out.isEmpty() ? QStringLiteral("?") : out;
    };
    const QString mine = word(a);
    for (const Account &b : all) {
        if (b.slot != a.slot && word(b).at(0).toUpper() == mine.at(0).toUpper())
            return mine.at(0).toUpper() + mine.mid(1, 1).toLower();
    }
    return QString(mine.at(0).toUpper());
}

// The same as short as a tag on a chat needs it: whose it is when two are on one server, else the server.
inline QString tagName(const Account &a, const QVector<Account> &all)
{
    return sharesServer(a, all) ? person(a) : title(a, all);
}

// Where the accounts are on screen, with two or more of them: a column at the window's left edge (the default),
// a menu on the user's own picture, which is also what a window too narrow for the column has, or the chats of all
// in one list with a tab for each. Kept with the app's other looks (the "TalQ" store), and synced.
enum class View { Column, Menu, List };
inline QString viewKey() { return QStringLiteral("Accounts/view"); }
inline QString id(View v)
{
    return v == View::Menu ? QStringLiteral("menu") : v == View::List ? QStringLiteral("list") : QStringLiteral("column");
}
inline View view(const QSettings &looks)
{
    const QString kept = looks.value(viewKey()).toString();
    return kept == QLatin1String("menu") ? View::Menu : kept == QLatin1String("list") ? View::List : View::Column;
}
// In the one list: everybody's chats, or only the account's on screen (of this computer alone, not synced).
inline QString togetherKey() { return QStringLiteral("Accounts/together"); }

// The sign-in data only; the files of the account are for removeDataDir().
inline void remove(QSettings &s, const QString &slot)
{
    if (!isSlot(slot))
        return;
    for (const char *name : { "serverUrl", "user", "userId", "displayName", "serverName", "password" })
        s.remove(key(slot, name));
    if (!slot.isEmpty()) {
        s.remove(QStringLiteral("accounts/") + slot);
        QStringList slots_ = s.value(slotsKey()).toStringList();
        slots_.removeAll(slot);
        if (slots_.isEmpty()) s.remove(slotsKey());
        else                  s.setValue(slotsKey(), slots_);
    }
    if (s.value(activeKey()).toString() == slot)
        s.remove(activeKey());
}

// Another slot that already has this very person on this very server.
inline bool isDuplicate(const QSettings &s, const QString &slot, QString *other)
{
    const Account a = read(s, slot);
    const QString scope = accountScopeKey(a.serverUrl, a.userId);
    if (scope.isEmpty())
        return false;
    for (const Account &b : list(s)) {
        if (b.slot != slot && accountScopeKey(b.serverUrl, b.userId) == scope) {
            if (other) *other = b.slot;
            return true;
        }
    }
    return false;
}

inline QString credentialTarget(const QString &slot)
{
    const QString first = QString::fromWCharArray(profile::credentialPrefix()) + QStringLiteral("NextcloudAppPassword");
    return slot.isEmpty() ? first : first + QLatin1Char('/') + slot;
}

// Where files that belong to one account are.
inline QString dataDir(const QString &slot)
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return slot.isEmpty() || !isSlot(slot) ? base : base + QStringLiteral("/accounts/") + slot;
}

// An added account's own folder, with what is in it. Never the first account's: that is TalQ's whole data folder.
inline bool removeDataDir(const QString &slot)
{
    if (slot.isEmpty() || !isSlot(slot))
        return false;
    return QDir(dataDir(slot)).removeRecursively();
}

} // namespace talq::accounts
