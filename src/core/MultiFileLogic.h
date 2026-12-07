// Sending several files in one go (paste, drop, the file dialog) -- the decisions that need no
// widget or network, so they are tested on their own (tests/multi_file_logic_test.cpp).
//
// Until this existed the composer held ONE staged file: pasting or dropping several kept the
// first (or, for a drop that emitted each, the last) and said nothing about the rest, and the
// Send-file dialog was single-select.
//
//   * addStaged        what is staged after more files arrive: duplicates are not added twice,
//                      what is not a file (a folder) is skipped, and a cap stops an accidental
//                      "select all" of a huge folder. EVERYTHING that is left out is COUNTED,
//                      so the composer can say so; nothing is dropped silently.
//   * uploadNameFor    the name a file is uploaded under (the one sanitiser, shared with
//                      MessageListModel so the queue and the engine cannot disagree).
//   * uniqueUploadNames  names made distinct within one batch. Two files called "image.png" from
//                      two folders would otherwise be uploaded to the SAME path, the second
//                      replacing the first: both shares would then point at the second file.
//   * numberedName / suffixedName  the name an upload takes when its own is already on the server
//                      from an EARLIER send: "report (2).pdf" (the first number a WebDAV PROPFIND
//                      finds free), or "report-7f3a9c01.pdf" when that check cannot be made.
//   * davFileIdNumber / sharePostedInPage  whether a share that failed already posted its file
//                      message: the history check before the one re-share (Talk stores the message
//                      before it answers, so a failed share may be in the room already).
//   * captionIndexFor  which file of a batch carries the caption: the LAST of a batch that arrives as
//                      an album (2 to 10 pictures and videos, not a reply; core/AlbumLogic.h), else
//                      the first.

#pragma once

#include "core/AlbumLogic.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMimeDatabase>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>

namespace talq::multifile {

// More than this many files in one message is almost certainly an accident (a select-all in a
// folder), and every one of them is an upload the user has to wait for.
constexpr int kMaxFiles = 50;
// How many incoming paths are looked at on disk at most. A paste or a drop can carry any number of
// paths (a clipboard is not under the user's eye), and each look is a stat that can block on a dead
// or slow network share (or reach out to a remote host named in a UNC path) -- on the UI thread.
// Everything beyond this is counted as left out, never touched.
constexpr int kMaxInspected = 4 * kMaxFiles;

struct AddResult {
    QStringList files;     // the staged list afterwards, in send order (captionIndexFor says which carries the caption)
    int added = 0;
    int duplicates = 0;    // already staged
    int notFiles = 0;      // a folder
    int missing = 0;       // a path that is not there (moved or deleted since it was copied/dragged)
    int overLimit = 0;     // left out because kMaxFiles was reached
};

inline QString normalizedPath(const QString &p)
{
    QString n = QDir::cleanPath(p);
#ifdef Q_OS_WIN
    n = n.toLower();       // Windows paths compare without case
#endif
    return n;
}

inline bool isRegularFile(const QString &path)
{
    const QFileInfo fi(path);
    return fi.exists() && fi.isFile();
}

inline bool pathExists(const QString &path)
{
    return QFileInfo::exists(path);
}

// Add `incoming` after `staged`. `isFile` and `exists` are injectable so a test needs no files on
// disk. A path that is not a file is a FOLDER if it exists and MISSING if it does not: a shortcut
// whose target is gone, or a file moved between the copy and the paste, is not "a folder".
inline AddResult addStaged(const QStringList &staged, const QStringList &incoming,
                           const std::function<bool(const QString &)> &isFile = isRegularFile,
                           int maxFiles = kMaxFiles,
                           const std::function<bool(const QString &)> &exists = pathExists,
                           int maxInspected = kMaxInspected)
{
    AddResult r;
    r.files = staged;
    // Every path seen so far (staged, added, or refused): a repeat is a duplicate and costs no look.
    QSet<QString> seen;
    for (const QString &p : staged)
        seen.insert(normalizedPath(p));
    int inspected = 0;
    for (const QString &p : incoming) {
        if (p.isEmpty())
            continue;
        const QString key = normalizedPath(p);       // string work only, no disk
        if (seen.contains(key)) {
            ++r.duplicates;
            continue;
        }
        seen.insert(key);
        // The cap comes BEFORE the look at the disk: a full list, or a flood of paths, must not cost
        // a stat per entry.
        if (r.files.size() >= maxFiles || inspected >= maxInspected) {
            ++r.overLimit;
            continue;
        }
        ++inspected;
        if (!isFile(p)) {
            if (exists(p)) ++r.notFiles; else ++r.missing;
            continue;
        }
        r.files.append(p);
        ++r.added;
    }
    return r;
}

// Which file of a batch carries the caption, by index. A batch arrives as ONE album
// (core/AlbumLogic.h) only when it is kMinItems to kMaxItems pictures and videos and not a reply, and
// an album's caption is the text of its LAST message: text on any earlier file would end the album
// there. Anything else keeps the caption on the first file, as before, because it arrives as separate
// messages and the first is where the reader starts:
//   * one file, documents, a mix;
//   * a reply (`reply`: the reply bar is up): the reply goes on EVERY file and a reply is never in an
//     album, so the files arrive as separate quoted messages;
//   * more files than an album holds: the first kMaxItems would be an album WITHOUT the caption and
//     the caption would sit under a lone photo after it.
// `reply` has no default on purpose: every caller must say whether the batch answers a message.
inline int captionIndexFor(const QStringList &mimes, bool reply)
{
    if (reply || mimes.size() < talq::album::kMinItems || mimes.size() > talq::album::kMaxItems)
        return 0;
    for (const QString &mime : mimes) {
        if (!talq::album::isAlbumMime(mime))
            return 0;
    }
    return int(mimes.size()) - 1;
}

// The type a local file will have, from its NAME only: nothing is read, so a path on a slow or dead
// share costs no wait on the UI thread. The server types an upload by its extension too.
inline QString mimeForName(const QString &path)
{
    return QMimeDatabase().mimeTypeForFile(path, QMimeDatabase::MatchExtension).name();
}

inline int captionIndexForPaths(const QStringList &paths, bool reply)
{
    QStringList mimes;
    for (const QString &p : paths)
        mimes.append(mimeForName(p));
    return captionIndexFor(mimes, reply);
}

// The name a file is uploaded under: its own file name made safe for a WebDAV path.
inline QString uploadNameFor(const QString &path)
{
    QString name = QFileInfo(path).fileName();
    name.remove(QRegularExpression(QStringLiteral("[/\\\\?#%]")));
    name.replace(QStringLiteral(".."), QStringLiteral("_"));
    if (name.isEmpty())
        name = QStringLiteral("upload");
    return name;
}

// `name` with `tag` added before its extension ("report.pdf", " (2)" -> "report (2).pdf"). A leading
// dot (".gitignore") is no extension.
inline QString taggedName(const QString &name, const QString &tag)
{
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    return dot > 0 ? name.left(dot) + tag + name.mid(dot) : name + tag;
}

// The n-th name of a kind: the name itself for 1, "report (n).pdf" after that.
inline QString numberedName(const QString &name, int n)
{
    return n <= 1 ? name : taggedName(name, QStringLiteral(" (%1)").arg(n));
}

// The fallback when the server could not be asked whether a name is free: a short random `tag`
// ("report-7f3a9c01.pdf"), so the upload cannot replace an earlier one.
inline QString suffixedName(const QString &name, const QString &tag)
{
    return taggedName(name, QStringLiteral("-") + tag);
}

// `names` made distinct from each other, in order, keeping the first of a kind as it is:
// "a.png", "a.png" -> "a.png", "a (2).png". Compared without case (Windows, and a Nextcloud
// whose storage is case-insensitive would treat "A.png" and "a.png" as one file).
inline QStringList uniqueUploadNames(const QStringList &names)
{
    QStringList out;
    QSet<QString> used;
    for (const QString &name : names) {
        QString candidate = name;
        int n = 1;
        while (used.contains(candidate.toLower()))
            candidate = numberedName(name, ++n);
        used.insert(candidate.toLower());
        out.append(candidate);
    }
    return out;
}

// The file id in a WebDAV OC-FileId header, as Talk's file parameter gives it: the header is the
// id zero-padded to 8 digits followed by the instance id ("00000123oc1a2b3c4d" -> 123). 0 when
// there is none.
inline qint64 davFileIdNumber(const QString &ocFileId)
{
    int n = 0;
    while (n < ocFileId.size() && ocFileId.at(n) >= QLatin1Char('0') && ocFileId.at(n) <= QLatin1Char('9'))
        ++n;
    return n > 0 ? ocFileId.left(n).toLongLong() : 0;
}

// Whether a page of the room's history (newest messages, as the chat API gives them) holds the
// file message of OUR share: its referenceId (Talk copies the share request's referenceId onto
// the message; the share's talkMetaData carries it too), or the file just uploaded -- by its id,
// which no earlier message can name, or by its path, on a message newer than `newerThanId` (an
// earlier share of the same path would otherwise read as this one; 0 = no path match).
inline bool sharePostedInPage(const QJsonArray &page, const QString &referenceId, qint64 fileId,
                              const QString &path, qint64 newerThanId)
{
    const auto trimmed = [](QString p) {
        while (p.startsWith(QLatin1Char('/'))) p.remove(0, 1);
        return p;
    };
    const QString wantedPath = trimmed(path);
    for (const QJsonValue &v : page) {
        const QJsonObject msg = v.toObject();
        if (!referenceId.isEmpty()) {
            if (msg.value(QStringLiteral("referenceId")).toString() == referenceId)
                return true;
            const QJsonValue meta = msg.value(QStringLiteral("talkMetaData"));
            const QJsonObject metaObject = meta.isObject()
                ? meta.toObject()
                : QJsonDocument::fromJson(meta.toString().toUtf8()).object();
            if (metaObject.value(QStringLiteral("referenceId")).toString() == referenceId)
                return true;
        }
        const qint64 messageId = msg.value(QStringLiteral("id")).toVariant().toLongLong();
        const QJsonObject params = msg.value(QStringLiteral("messageParameters")).toObject();
        for (const QJsonValue &p : params) {
            const QJsonObject file = p.toObject();
            if (file.value(QStringLiteral("type")).toString() != QLatin1String("file"))
                continue;
            if (fileId > 0 && file.value(QStringLiteral("id")).toVariant().toLongLong() == fileId)
                return true;
            if (!wantedPath.isEmpty() && newerThanId > 0 && messageId > newerThanId
                && trimmed(file.value(QStringLiteral("path")).toString()) == wantedPath)
                return true;
        }
    }
    return false;
}

} // namespace talq::multifile
