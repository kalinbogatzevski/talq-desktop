#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QPixmap>
#include <QSet>
#include <QString>
#include <QVector>
#include <functional>

// Stickers. Talk knows none, so a sticker travels as an ordinary message: its text is one emoji, and its referenceId
// (which Talk hands to every client) names the picture: "talq-st/<d|a>/<set>/<sticker>/<random hex>". TalQ draws the
// picture from the set it has; any other client, or a TalQ without that set, shows the emoji. Nothing is uploaded.
//
// Sets are folders with a set.json (scripts/make-sticker-set.py): the app's own under :/stickers, those of the user's
// server, and public ones. A sticker of a set that is not here is looked for once, on the user's server and then in the
// public repository, and shows as soon as it is there: a new set needs no new TalQ. Only these two places are ever asked,
// never an address out of a message.
namespace talq::stickers {

struct Sticker {
    QString id, emoji, name;
};
struct Set {
    QString id, name;
    QVector<Sticker> stickers;
    QString dir;        // where its pictures are
    int rev = 0;        // the server's own count; 0 for the app's sets
};

// "<set>/<sticker>" is a sticker's key. Empty for a referenceId that names none.
QString keyFromReference(const QString &referenceId);
QString makeReference(const QString &key);

class Store : public QObject
{
    Q_OBJECT
public:
    static Store &instance();

    const QVector<Set> &sets() const { return m_sets; }
    const Sticker *find(const QString &key) const;
    // The sticker a message shows, or empty: its text must be the sticker's own emoji, so a message can never say
    // one thing to TalQ and another to everybody else.
    // One that is not here is looked for; changed() follows when it came.
    QString keyForMessage(const QString &referenceId, const QString &plainText);
    // `px`: device pixels. Null when the picture cannot be read.
    QPixmap pixmap(const QString &key, int px);

    QStringList recent() const;                 // keys, newest first
    void noteUsed(const QString &key);

    // `fetch` asks the user's own server for a path ("/talq/...") or the public repository (an https address) and
    // answers with the body (empty: failed).
    using Fetch = std::function<void(const QString &where, std::function<void(const QByteArray &)>)>;
    void setFetch(const Fetch &fetch) { m_fetch = fetch; }
    void refreshFromServer();
    void forgetServerSets();                    // signed out

    // Null when it is no valid set.json. Public for the test.
    static bool parseSet(const QByteArray &json, Set *out);

signals:
    void changed();

private:
    Store();
    void load();
    void lookFor(const QString &set);
    void fetchSet(const QString &base, const QString &dir, const QString &id, int rev, std::function<void()> failed = {});
    static QString dirFor(const char *kind);    // "server" or "public"

    QVector<Set> m_sets;
    QHash<QString, QPixmap> m_pixmaps;          // "<key>@<px>"
    Fetch m_fetch;
    QSet<QString> m_lookedFor;                  // sets asked for in this run, found or not
    quint64 m_gen = 0;                          // supersedes fetches of an earlier sign-in
};

} // namespace talq::stickers
