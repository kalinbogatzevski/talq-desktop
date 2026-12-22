#include "core/StickerStore.h"

#include <QDir>
#include <QFile>
#include <QImageReader>
#include <QBuffer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <memory>

// Sets of the server: an administrator may offer sets of their own at <server>/talq/stickers/, readable without a login:
//   index.json          {"v":1,"sets":[{"id":"office","rev":3}]}
//   office/set.json     as the app's own; office/<sticker>.png, PNG with alpha, 320 px
// A set is fetched again when its rev changes, whole, and used only once every picture of it is here.
namespace talq::stickers {

namespace {

const QString kPublicSets = QStringLiteral("https://raw.githubusercontent.com/kalinbogatzevski/talq-stickers/main/");
constexpr int kMaxLooks = 20;   // sets asked for in one run: a message can name any
constexpr int kLookAgainMs = 5 * 60'000;
constexpr int kMaxOffers = 60;  // of the public collection's list
constexpr int kMaxSets = 12, kMaxStickers = 60, kMaxPicture = 200 * 1024, kMaxSide = 1024, kRecent = 16;

bool validId(const QString &s, int max)
{
    static const QRegularExpression re(QStringLiteral("^[a-z0-9](?:[a-z0-9-]*[a-z0-9])?$"));
    return s.size() <= max && re.match(s).hasMatch();
}

// An emoji with and without its variation selector is the same one.
QString bare(QString s) { return s.remove(QChar(0xFE0F)).trimmed(); }

bool isPng(const QByteArray &data)
{
    if (data.isEmpty() || data.size() > kMaxPicture) return false;
    QBuffer b;
    b.setData(data);
    b.open(QIODevice::ReadOnly);
    QImageReader r(&b, "png");
    const QSize s = r.size();
    return r.canRead() && s.isValid() && s.width() <= kMaxSide && s.height() <= kMaxSide;
}

} // namespace

QString keyFromReference(const QString &referenceId)
{
    static const QRegularExpression re(
        QStringLiteral("^talq-st/[da]/([a-z0-9-]{2,16})/([a-z0-9-]{1,20})/[0-9a-f]{8,}$"));
    const QRegularExpressionMatch m = re.match(referenceId);
    return m.hasMatch() ? m.captured(1) + QLatin1Char('/') + m.captured(2) : QString();
}

QString makeReference(const QString &key)
{
    // 64 characters at most, Talk's limit: 10 + 16 + 1 + 20 + 1 + 16.
    return QStringLiteral("talq-st/d/%1/%2").arg(key,
        QStringLiteral("%1").arg(QRandomGenerator::system()->generate64(), 16, 16, QLatin1Char('0')));
}

Store &Store::instance()
{
    static Store s;
    return s;
}

Store::Store()
{
    m_added = QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ")).value(QStringLiteral("Stickers/added")).toStringList();
    load();
}

QString Store::dirFor(const char *kind)
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/stickers/") + QLatin1String(kind);
}

bool Store::parseSet(const QByteArray &json, Set *out)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    Set s;
    s.id = o.value(QStringLiteral("id")).toString();
    s.name = o.value(QStringLiteral("name")).toString().left(40);
    s.author = o.value(QStringLiteral("author")).toString().left(60);
    if (o.value(QStringLiteral("v")).toInt() != 1 || !validId(s.id, 16) || s.id.size() < 2 || s.name.isEmpty()) return false;
    QSet<QString> seen;
    for (const QJsonValue &v : o.value(QStringLiteral("stickers")).toArray()) {
        const QJsonObject e = v.toObject();
        Sticker k{ e.value(QStringLiteral("id")).toString(), e.value(QStringLiteral("emoji")).toString(),
                   e.value(QStringLiteral("name")).toString().left(60) };
        if (!validId(k.id, 20) || k.emoji.isEmpty() || k.emoji.size() > 16 || seen.contains(k.id)) return false;
        seen.insert(k.id);
        s.stickers.append(k);
    }
    if (s.stickers.isEmpty() || s.stickers.size() > kMaxStickers) return false;
    *out = s;
    return true;
}

void Store::load()
{
    m_sets.clear();
    m_pixmaps.clear();
    const auto add = [this](const QString &dir) {
        QFile f(dir + QStringLiteral("/set.json"));
        Set s;
        if (!f.open(QIODevice::ReadOnly) || !parseSet(f.readAll(), &s)) return;
        s.dir = dir;
        s.fromCollection = dir.startsWith(dirFor("public"));
        QFile rev(dir + QStringLiteral("/rev"));
        if (rev.open(QIODevice::ReadOnly)) s.rev = rev.readAll().trimmed().toInt();
        for (Set &have : m_sets) {
            if (have.id != s.id) continue;
            // The first one stays, unless the public one has grown since this TalQ was built.
            if (have.dir.startsWith(QLatin1Char(':')) && s.stickers.size() > have.stickers.size()) { have = s; have.fromCollection = false; }
            return;
        }
        m_sets.append(s);
    };
    QFile order(QStringLiteral(":/stickers/order.json"));
    if (order.open(QIODevice::ReadOnly))
        for (const QJsonValue &v : QJsonDocument::fromJson(order.readAll()).array()) add(QStringLiteral(":/stickers/") + v.toString());
    for (const char *kind : { "server", "public" }) {
        const QDir d(dirFor(kind));
        for (const QString &id : d.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name))
            if (validId(id, 16)) add(d.filePath(id));
    }
    for (const Set &s : std::as_const(m_sets)) m_bringing.remove(s.id);
}

const Sticker *Store::find(const QString &key) const
{
    const QString set = key.section(QLatin1Char('/'), 0, 0), id = key.section(QLatin1Char('/'), 1, 1);
    for (const Set &s : m_sets)
        if (s.id == set)
            for (const Sticker &k : s.stickers)
                if (k.id == id) return &k;
    return nullptr;
}

QString Store::keyForMessage(const QString &referenceId, const QString &plainText)
{
    if (!referenceId.startsWith(QLatin1String("talq-st/"))) return {};
    const QString key = keyFromReference(referenceId);
    const Sticker *s = key.isEmpty() ? nullptr : find(key);
    if (!s && !key.isEmpty()) lookFor(key.section(QLatin1Char('/'), 0, 0));
    return s && bare(plainText) == bare(s->emoji) ? key : QString();
}

void Store::lookFor(const QString &set)
{
    if (!m_fetch || !validId(set, 16)) return;
    // The network may have been away: again after a while, when the message is drawn again.
    const auto before = m_lookedFor.constFind(set);
    if (before == m_lookedFor.constEnd() ? m_lookedFor.size() >= kMaxLooks : !before->hasExpired(kLookAgainMs)) return;
    m_lookedFor[set].start();
    // Out of the painter's layout pass, which is where this is found out.
    QMetaObject::invokeMethod(this, [this, set]() {
        fetchSet(QStringLiteral("/talq/stickers/"), dirFor("server"), set, 0, [this, set]() {
            fetchSet(kPublicSets, dirFor("public"), set, 0);
        });
    }, Qt::QueuedConnection);
}

QPixmap Store::pixmap(const QString &key, int px)
{
    const QString at = key + QLatin1Char('@') + QString::number(px);
    const auto it = m_pixmaps.constFind(at);
    if (it != m_pixmaps.constEnd()) return *it;
    QPixmap pm;
    const QString set = key.section(QLatin1Char('/'), 0, 0), id = key.section(QLatin1Char('/'), 1, 1);
    for (const Set &s : std::as_const(m_sets)) {
        if (s.id != set || !find(key)) continue;
        const QImage img(s.dir + QLatin1Char('/') + id + QStringLiteral(".png"), "png");
        if (!img.isNull()) pm = QPixmap::fromImage(img.scaled(px, px, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        break;
    }
    if (pm.isNull()) {
        const auto offered = m_offerPictures.constFind(key);
        const QImage img = offered == m_offerPictures.constEnd() ? QImage() : QImage::fromData(*offered, "png");
        if (!img.isNull()) pm = QPixmap::fromImage(img.scaled(px, px, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
    if (m_pixmaps.size() > 400) m_pixmaps.clear();
    m_pixmaps.insert(at, pm);
    return pm;
}

QStringList Store::recent() const
{
    QStringList out;
    for (const QString &key : QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ")).value(QStringLiteral("Stickers/recent")).toStringList())
        if (find(key)) out << key;
    return out;
}

void Store::noteUsed(const QString &key)
{
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    QStringList list = s.value(QStringLiteral("Stickers/recent")).toStringList();
    list.removeAll(key);
    list.prepend(key);
    s.setValue(QStringLiteral("Stickers/recent"), QStringList(list.mid(0, kRecent)));
}

void Store::forgetServerSets()
{
    ++m_gen;
    m_signedIn = false;
    m_lookedFor.clear();
    if (!QDir(dirFor("server")).exists()) return;
    QDir(dirFor("server")).removeRecursively();
    load();
    emit changed();
}

void Store::refreshFromServer()
{
    if (!m_fetch) return;
    m_signedIn = true;
    for (const QString &id : std::as_const(m_added))
        if (isComing(id) && !m_bringing.contains(id)) { askCollection(); break; }
    const quint64 gen = m_gen;     // only a sign-out makes what is on its way worthless
    m_asked.start();
    m_fetch(QStringLiteral("/talq/stickers/index.json"), [this, gen](const QByteArray &body) {
        if (gen != m_gen) return;
        const QJsonObject o = QJsonDocument::fromJson(body).object();
        if (o.value(QStringLiteral("v")).toInt() != 1) return;   // no such page here, or a newer form: what is here stays
        QHash<QString, int> offered;
        for (const QJsonValue &v : o.value(QStringLiteral("sets")).toArray()) {
            const QString id = v.toObject().value(QStringLiteral("id")).toString();
            if (validId(id, 16) && offered.size() < kMaxSets) offered.insert(id, v.toObject().value(QStringLiteral("rev")).toInt());
        }
        bool gone = false;
        const QDir dir(dirFor("server"));
        for (const QString &id : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            if (!offered.contains(id)) { QDir(dir.filePath(id)).removeRecursively(); gone = true; }
        if (gone) { load(); emit changed(); }
        for (auto it = offered.cbegin(); it != offered.cend(); ++it) {
            bool have = false;
            for (const Set &s : std::as_const(m_sets)) have |= s.id == it.key() && (s.dir.startsWith(QLatin1Char(':')) || s.rev == it.value());
            if (!have) fetchSet(QStringLiteral("/talq/stickers/"), dirFor("server"), it.key(), it.value());
        }
    });
}

QVector<Set> Store::pickerSets() const
{
    QVector<Set> out;
    for (const Set &s : m_sets)
        if (!s.fromCollection || m_added.contains(s.id)) out << s;
    return out;
}

bool Store::isComing(const QString &id) const
{
    if (!m_added.contains(id)) return false;
    for (const Set &s : m_sets)
        if (s.id == id) return false;
    return true;
}

void Store::askCollection()
{
    if (!m_fetch || m_collection == Collection::Asking) return;
    m_collection = Collection::Asking;
    emit offersChanged();
    m_fetch(kPublicSets + QStringLiteral("index.json"), [this](const QByteArray &body) {
        const QJsonObject o = QJsonDocument::fromJson(body).object();
        if (o.value(QStringLiteral("v")).toInt() != 1) {
            m_collection = Collection::Failed;
            emit offersChanged();
            return;
        }
        QVector<Offer> offers;
        for (const QJsonValue &v : o.value(QStringLiteral("sets")).toArray()) {
            const QJsonObject e = v.toObject();
            Offer f{ e.value(QStringLiteral("id")).toString(), e.value(QStringLiteral("name")).toString().left(40),
                     e.value(QStringLiteral("author")).toString().left(60), {}, e.value(QStringLiteral("count")).toInt(),
                     e.value(QStringLiteral("rev")).toInt() };
            for (const QJsonValue &k : e.value(QStringLiteral("show")).toArray())
                if (validId(k.toString(), 20) && f.show.size() < 4) f.show << k.toString();
            const Set *here = nullptr;
            for (const Set &s : std::as_const(m_sets)) if (s.id == f.id) here = &s;
            if (!validId(f.id, 16) || f.id.size() < 2 || f.name.isEmpty() || (here && !here->fromCollection)
                || offers.size() >= kMaxOffers) continue;
            offers << f;
            if (here) {
                if (here->rev != f.rev) fetchSet(kPublicSets, dirFor("public"), f.id, f.rev);
                continue;
            }
            for (const QString &k : std::as_const(f.show)) {
                const QString key = f.id + QLatin1Char('/') + k;
                if (m_offerPictures.contains(key)) continue;
                m_fetch(kPublicSets + key + QStringLiteral(".png"), [this, key](const QByteArray &png) {
                    if (!isPng(png)) return;
                    m_offerPictures.insert(key, png);
                    m_pixmaps.clear();
                    emit offersChanged();
                });
            }
        }
        m_offers = offers;
        m_collection = Collection::Here;
        bringAdded();
        emit offersChanged();
    });
}

void Store::bring(const QString &id)
{
    int rev = -1;
    for (const Offer &f : std::as_const(m_offers)) if (f.id == id) rev = f.rev;
    for (const Set &s : std::as_const(m_sets)) if (s.id == id) return;
    if (rev < 0 || m_bringing.contains(id)) return;
    m_bringing.insert(id);
    fetchSet(kPublicSets, dirFor("public"), id, rev, [this, id]() {
        m_bringing.remove(id);   // an added one stays added: it is looked for again (bringAdded)
        emit offersChanged();
    });
    emit offersChanged();
}

// Added sets that are not here yet: added on another device, or the network was away.
void Store::bringAdded()
{
    for (const QString &id : std::as_const(m_added))
        if (isComing(id)) bring(id);
}

// What was removed is remembered too, so that settings sync can tell "removed" from "never added".
void Store::keepAdded(const QString &id, bool added)
{
    QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    m_added = s.value(QStringLiteral("Stickers/added")).toStringList();
    QStringList removed = s.value(QStringLiteral("Stickers/removed")).toStringList();
    m_added.removeAll(id);
    removed.removeAll(id);
    (added ? m_added : removed) << id;
    while (removed.size() > kMaxOffers) removed.removeFirst();
    s.setValue(QStringLiteral("Stickers/added"), m_added);
    s.setValue(QStringLiteral("Stickers/removed"), removed);
}

void Store::addSet(const QString &id)
{
    if (!validId(id, 16) || id.size() < 2) return;
    if (!m_added.contains(id)) {
        keepAdded(id, true);
        emit addedChanged(id);
        emit changed();
    }
    if (!isComing(id)) return;
    bool offered = false;
    for (const Offer &f : std::as_const(m_offers)) offered |= f.id == id;
    if (offered) bring(id);
    else askCollection();          // it brings the added ones
}

void Store::removeSet(const QString &id)
{
    // Its pictures stay: messages show them.
    if (!validId(id, 16) || id.size() < 2) return;
    keepAdded(id, false);
    emit addedChanged(id);
    emit changed();
}

void Store::refreshIfDue()
{
    // Its answer is tiny; a set comes again only when its rev went up.
    constexpr int kGapMs = 30'000;
    if (m_signedIn && (!m_asked.isValid() || m_asked.hasExpired(kGapMs))) refreshFromServer();
}

void Store::fetchSet(const QString &from, const QString &into, const QString &id, int rev, std::function<void()> failed)
{
    const quint64 gen = m_gen;
    const QString base = from + id + QLatin1Char('/');
    m_fetch(base + QStringLiteral("set.json"), [this, into, id, rev, base, gen, failed](const QByteArray &json) {
        Set set;
        if (gen != m_gen) return;
        if (!parseSet(json, &set) || set.id != id) { if (failed) failed(); return; }
        struct Job { int left; bool bad = false; QHash<QString, QByteArray> files; };
        auto job = std::make_shared<Job>();
        job->left = int(set.stickers.size());
        for (const Sticker &s : std::as_const(set.stickers)) {
            const QString name = s.id + QStringLiteral(".png");
            m_fetch(base + name, [this, job, name, json, into, id, rev, gen, failed](const QByteArray &png) {
                if (isPng(png)) job->files.insert(name, png); else job->bad = true;
                if (--job->left > 0 || gen != m_gen) return;
                if (job->bad) { if (failed) failed(); return; }
                job->files.insert(QStringLiteral("set.json"), json);
                job->files.insert(QStringLiteral("rev"), QByteArray::number(rev));
                const QString dir = into + QLatin1Char('/') + id;
                QDir(dir).removeRecursively();
                bool ok = QDir().mkpath(dir);
                for (auto it = job->files.cbegin(); ok && it != job->files.cend(); ++it) {
                    QSaveFile f(dir + QLatin1Char('/') + it.key());
                    ok = f.open(QIODevice::WriteOnly) && f.write(it.value()) == it.value().size() && f.commit();
                }
                if (!ok) QDir(dir).removeRecursively();
                load();
                emit changed();
            });
        }
    });
}

} // namespace talq::stickers
