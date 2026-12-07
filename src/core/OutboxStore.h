#pragma once

// The send outbox on disk: the composer messages and text forwards the server has not confirmed
// yet, kept between two runs of the app so a quit, a crash or an update cannot lose them
// (MessageListModel's outbox; the re-send rules are SendRetryPolicy.h). Qt Core only, no widgets,
// no network.
//
// ONE small JSON file of ONE account (owner = user + server, the outbox's own key):
//   {"version":1,"owner":"<user>@<server>","messages":[{...}, ...]}
// written whole with QSaveFile (a temp file renamed over the old one: whole or not at all), in send
// order. Plain text, like the message cache. The rules the model keeps around it:
//   - written whenever an entry is added, changes state or leaves, and BEFORE every POST starts;
//   - an empty outbox removes the file;
//   - a file of another account is never handed out (and the next write replaces it);
//   - deleted on logout and on an account change (MessageListModel::clearOutbox);
//   - what is read back is only ever re-sent through the check-then-resend path: a kept message's
//     first attempt is UNKNOWN (it may be on the server), never re-POSTed blind.
// A file that does not parse, is of a newer version, or names another owner reads as empty; one
// malformed message is skipped, the rest are kept.

#include <QByteArray>
#include <QDir>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QString>
#include <QVector>

namespace talq::outboxstore {

constexpr int kVersion = 1;

// What is kept of one outbox message: everything needed to send it again exactly as it was sent,
// and to judge from the history whether it already landed. Never the rendered text.
struct Record {
    QString     token;
    QString     referenceId;
    QString     text;                 // exactly as POSTed (bot @-mention included)
    int         replyToId = 0;
    QJsonObject replyTo;              // the parent as the quote draws it; may be empty
    int         threadId = 0;
    bool        silent = false;
    bool        forward = false;      // a forward from another room (only says so when it fails)
    qint64      sentAtSecs = 0;       // client clock, the bubble's time
    qint64      sentAtMs = 0;
    int         knownNewestId = 0;    // newest server id known in the room before the first POST
    int         readMarkerAtSend = 0;
    int         postAttempts = 0;
    bool        everPosted = false;   // a POST was started (written before it leaves)
    bool        permanent = false;    // given up: only the user's Retry continues it
    int         lastStatus = 0;
    qint64      lastPostMs = 0;       // when the last POST started (0 = none)
};

// <AppData>/unsent_messages.json. Resolved when asked: the application and organisation names that
// AppDataLocation is built from are set in main(), after some objects exist.
inline QString defaultPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
         + QStringLiteral("/unsent_messages.json");
}

inline QJsonObject toJson(const Record &r)
{
    QJsonObject o;
    o[QStringLiteral("token")] = r.token;
    o[QStringLiteral("referenceId")] = r.referenceId;
    o[QStringLiteral("text")] = r.text;
    if (r.replyToId > 0) o[QStringLiteral("replyToId")] = r.replyToId;
    if (!r.replyTo.isEmpty()) o[QStringLiteral("replyTo")] = r.replyTo;
    if (r.threadId > 0) o[QStringLiteral("threadId")] = r.threadId;
    if (r.silent) o[QStringLiteral("silent")] = true;
    if (r.forward) o[QStringLiteral("forward")] = true;
    o[QStringLiteral("sentAtSecs")] = double(r.sentAtSecs);
    o[QStringLiteral("sentAtMs")] = double(r.sentAtMs);
    o[QStringLiteral("knownNewestId")] = r.knownNewestId;
    o[QStringLiteral("readMarkerAtSend")] = r.readMarkerAtSend;
    o[QStringLiteral("postAttempts")] = r.postAttempts;
    o[QStringLiteral("everPosted")] = r.everPosted;
    o[QStringLiteral("permanent")] = r.permanent;
    o[QStringLiteral("lastStatus")] = r.lastStatus;
    o[QStringLiteral("lastPostMs")] = double(r.lastPostMs);
    return o;
}

// False for a message that could not be sent again as it was (no room, no text, no referenceId).
inline bool fromJson(const QJsonObject &o, Record *r)
{
    r->token = o.value(QStringLiteral("token")).toString();
    r->referenceId = o.value(QStringLiteral("referenceId")).toString();
    r->text = o.value(QStringLiteral("text")).toString();
    if (r->token.isEmpty() || r->referenceId.isEmpty() || r->text.trimmed().isEmpty())
        return false;
    r->replyToId = qMax(0, o.value(QStringLiteral("replyToId")).toInt());
    r->replyTo = o.value(QStringLiteral("replyTo")).toObject();
    r->threadId = qMax(0, o.value(QStringLiteral("threadId")).toInt());
    r->silent = o.value(QStringLiteral("silent")).toBool();
    r->forward = o.value(QStringLiteral("forward")).toBool();
    r->sentAtSecs = qint64(o.value(QStringLiteral("sentAtSecs")).toDouble());
    r->sentAtMs = qint64(o.value(QStringLiteral("sentAtMs")).toDouble());
    r->knownNewestId = qMax(0, o.value(QStringLiteral("knownNewestId")).toInt());
    r->readMarkerAtSend = qMax(0, o.value(QStringLiteral("readMarkerAtSend")).toInt());
    r->postAttempts = qMax(0, o.value(QStringLiteral("postAttempts")).toInt());
    r->everPosted = o.value(QStringLiteral("everPosted")).toBool();
    r->permanent = o.value(QStringLiteral("permanent")).toBool();
    r->lastStatus = o.value(QStringLiteral("lastStatus")).toInt();
    r->lastPostMs = qint64(o.value(QStringLiteral("lastPostMs")).toDouble());
    return true;
}

inline QByteArray encode(const QString &owner, const QVector<Record> &records)
{
    QJsonArray messages;
    for (const Record &r : records)
        messages.append(toJson(r));
    QJsonObject root;
    root[QStringLiteral("version")] = kVersion;
    root[QStringLiteral("owner")] = owner;
    root[QStringLiteral("messages")] = messages;
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

// The messages of `owner` in `bytes`; empty when they are not this owner's, of a newer version,
// or do not parse. `otherOwner` (optional) is set when the file is readable but another account's.
inline QVector<Record> decode(const QByteArray &bytes, const QString &owner,
                              bool *otherOwner = nullptr, bool *bad = nullptr)
{
    if (otherOwner) *otherOwner = false;
    if (bad) *bad = false;
    QVector<Record> out;
    if (owner.isEmpty() || bytes.isEmpty())
        return out;
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        if (bad) *bad = true;
        return out;
    }
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("version")).toInt() != kVersion) {
        if (bad) *bad = true;
        return out;
    }
    if (root.value(QStringLiteral("owner")).toString() != owner) {
        if (otherOwner) *otherOwner = true;
        return out;
    }
    const QJsonArray messages = root.value(QStringLiteral("messages")).toArray();
    for (const QJsonValue &v : messages) {
        Record r;
        if (v.isObject() && fromJson(v.toObject(), &r))
            out.append(r);
    }
    return out;
}

// `unreadable` (optional) is set when the file is there but could not be opened (locked, no
// access): that is not "nothing kept", and the caller must not write over it.
inline QVector<Record> load(const QString &path, const QString &owner, bool *otherOwner = nullptr,
                            bool *unreadable = nullptr)
{
    if (otherOwner) *otherOwner = false;
    if (unreadable) *unreadable = false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (unreadable) *unreadable = f.exists();
        return {};
    }
    const QByteArray bytes = f.readAll();
    f.close();
    bool bad = false;
    QVector<Record> out = decode(bytes, owner, otherOwner, &bad);
    // A file this version cannot read (damaged, or written by a newer TalQ) may still hold unsent
    // text: it is moved aside, never written over. If it cannot be moved, it counts as unreadable.
    if (bad && !bytes.isEmpty()) {
        const QString aside = path + QStringLiteral(".unreadable-")
            + QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMddHHmmss"));
        if (!QFile::rename(path, aside) && unreadable)
            *unreadable = true;
    }
    return out;
}

// Removes the file and any copy of it moved aside as unreadable (load): at logout and on an
// account change nothing of the unsent text may stay behind.
inline bool remove(const QString &path)
{
    const QFileInfo info(path);
    const QDir dir = info.absoluteDir();
    for (const QString &name : dir.entryList({info.fileName() + QStringLiteral(".unreadable-*")}, QDir::Files))
        QFile::remove(dir.filePath(name));
    return !info.exists() || QFile::remove(path);
}

// Writes the whole outbox of `owner`, or removes the file when it is empty. False when nothing
// could be written (the old file, if any, is then left as it was).
inline bool save(const QString &path, const QString &owner, const QVector<Record> &records)
{
    if (records.isEmpty())
        return remove(path);
    if (owner.isEmpty())
        return false;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    const QByteArray bytes = encode(owner, records);
    if (f.write(bytes) != bytes.size()) {
        f.cancelWriting();
        return false;
    }
    return f.commit();
}

} // namespace talq::outboxstore
