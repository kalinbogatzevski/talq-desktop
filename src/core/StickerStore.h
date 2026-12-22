#pragma once

#include <QByteArray>
#include <QElapsedTimer>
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
    QString id, name, author;
    QVector<Sticker> stickers;
    QString dir;        // where its pictures are
    int rev = 0;        // the server's own count; 0 for the app's sets
    bool fromCollection = false;   // public: drawn wherever it is met, in the picker only once it was added
};
// A set of the public collection, as its index.json tells of it.
struct Offer {
    QString id, name, author;
    QStringList show;   // a few of its stickers' ids, to look at before it is added
    int count = 0, rev = 0;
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
    // "Add stickers": the public collection is asked for its list only when the person opens that page.
    enum class Collection { Unknown, Asking, Failed, Here };
    void askCollection();
    Collection collection() const { return m_collection; }
    const QVector<Offer> &offers() const { return m_offers; }   // without the sets the app itself has
    QVector<Set> pickerSets() const;
    bool isAdded(const QString &id) const { return m_added.contains(id); }
    bool isComing(const QString &id) const;     // added, and still on its way
    // Fetches an offered set so that all of it can be looked at; it is not added by that.
    void bring(const QString &id);
    bool isBringing(const QString &id) const { return m_bringing.contains(id); }
    void addSet(const QString &id);             // stored first; its pictures come when they can
    void removeSet(const QString &id);
    void refreshIfDue();                        // the picker opens: new sets need no restart
    void forgetServerSets();                    // signed out

    // Null when it is no valid set.json. Public for the test.
    static bool parseSet(const QByteArray &json, Set *out);

signals:
    void addedChanged(const QString &id);       // a set was added or removed: settings sync
    void changed();
    void offersChanged();

private:
    Store();
    void load();
    void lookFor(const QString &set);
    void fetchSet(const QString &base, const QString &dir, const QString &id, int rev, std::function<void()> failed = {});
    static QString dirFor(const char *kind);    // "server" or "public"

    QVector<Set> m_sets;
    QHash<QString, QPixmap> m_pixmaps;          // "<key>@<px>"
    Fetch m_fetch;
    QHash<QString, QElapsedTimer> m_lookedFor;  // sets asked for in this run, and when: not found, they are asked for again later
    Collection m_collection = Collection::Unknown;
    QVector<Offer> m_offers;
    QHash<QString, QByteArray> m_offerPictures; // "<set>/<sticker>" of sets that are not here
    QSet<QString> m_bringing;
    void keepAdded(const QString &id, bool added);
    void bringAdded();
    QStringList m_added;                        // public sets the person added
    bool m_signedIn = false;
    QElapsedTimer m_asked;                      // when the server was last asked for its sets
    quint64 m_gen = 0;                          // supersedes fetches of an earlier sign-in
};

} // namespace talq::stickers
