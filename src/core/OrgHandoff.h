#pragma once
// Organisation handoff record, format 1. Branded builds only.
//
// A branded build writes this small JSON file a few seconds after every start.
// The unified TalQ app (one installer for everyone; the organisation is applied
// from its code, as the Android app does it) reads it on its first start to
// take an existing branded install over: the organisation code, where the old
// app keeps its settings, sign-in and data, and how to remove it. Nobody types
// a code and nobody signs in again.
//
// The branded build that first shipped this is meant to be the LAST branded
// build, so the writing side can never be patched again. Treat the format as a
// contract: raw facts only, new fields may be added, an existing field never
// changes its meaning.
//
// Where:   <LocalAppData>/TalQ/org-handoff.json  (QStandardPaths::
//          GenericDataLocation + "/TalQ"). Brand-neutral on purpose, and
//          outside both the branded and the generic app's own settings and
//          data folders.
//
// Fields (strings unless noted; a fact that could not be found is "" or absent):
//   format            int, 1
//   kind              "talq-org-handoff"
//   writtenAt         ISO-8601 UTC
//   writer            { app, organization, version, codename, exe, dir }
//                       app/organization are QCoreApplication's names, i.e.
//                       where Qt keeps this build's settings
//   channel           this build's update channel id
//   server            this build's default server URL
//   orgCode           the organisation (invite) code, as typed (trimmed)
//   settings          { format: "native", path }  path = QSettings().fileName(),
//                       the registry key holding server, user and every setting
//   dataDir           QStandardPaths::AppDataLocation   (message cache, folders)
//   cacheDir          QStandardPaths::CacheLocation
//   install           { uninstaller }  plus, when Windows lists this install
//                       under HKCU\...\Uninstall (matched by InstallLocation):
//                       { uninstallKey, displayName, displayVersion,
//                         uninstallString, quietUninstallString }
//   autostart         [ { runKey, valueName, command } ]  HKCU Run values that
//                       start this exe (empty array when none)
//   The app password is NOT here: it sits in Windows Credential Manager under
//   the same target in every build (AuthManager.cpp), so it carries over as is.
//
// Taking over: the reader writes "consumedAt" (ISO-8601 UTC) and "consumedBy"
// (its exe path) into the file. A writer that finds "consumedAt" set leaves the
// file alone, so a branded app started after the takeover (an old shortcut or a
// leftover autostart entry) cannot undo it.

#ifdef TALQ_BRANDED

#include "brand_identity.inc"   // private: TALQ_BRAND_SERVER_STR, TALQ_BRAND_UPDATE_CHANNEL
#include "brand_org_code.inc"   // private: TALQ_BRAND_ORG_CODE (never published)

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QDebug>

namespace talq::orghandoff {

inline constexpr int kFormat = 1;

inline QString recordPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
         + QStringLiteral("/TalQ/org-handoff.json");
}

// Windows paths compare case-insensitively and with either slash.
inline QString normPath(const QString &p)
{
    QString s = QDir::cleanPath(QDir::fromNativeSeparators(p.trimmed()));
    while (s.endsWith(QLatin1Char('/')) && s.size() > 3) s.chop(1);
    return s.toLower();
}

inline QJsonObject installFacts()
{
    QJsonObject o;
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList unins = QDir(appDir).entryList({QStringLiteral("unins*.exe")},
                                                     QDir::Files, QDir::Name);
    o.insert(QStringLiteral("uninstaller"), unins.isEmpty()
             ? QString() : QDir::toNativeSeparators(QDir(appDir).filePath(unins.first())));

    QSettings un(QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall"),
                 QSettings::NativeFormat);
    const QString want = normPath(appDir);
    const QStringList keys = un.childGroups();
    for (const QString &k : keys) {
        un.beginGroup(k);
        const QString loc = un.value(QStringLiteral("InstallLocation")).toString();
        if (!loc.isEmpty() && normPath(loc) == want) {
            o.insert(QStringLiteral("uninstallKey"),
                     QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\") + k);
            o.insert(QStringLiteral("displayName"), un.value(QStringLiteral("DisplayName")).toString());
            o.insert(QStringLiteral("displayVersion"), un.value(QStringLiteral("DisplayVersion")).toString());
            o.insert(QStringLiteral("uninstallString"), un.value(QStringLiteral("UninstallString")).toString());
            o.insert(QStringLiteral("quietUninstallString"), un.value(QStringLiteral("QuietUninstallString")).toString());
            un.endGroup();
            break;
        }
        un.endGroup();
    }
    return o;
}

inline QJsonArray autostartFacts()
{
    QJsonArray a;
    const QString runKey = QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run");
    QSettings run(runKey, QSettings::NativeFormat);
    const QString exe = normPath(QCoreApplication::applicationFilePath());
    const QStringList names = run.childKeys();
    for (const QString &n : names) {
        const QString cmd = run.value(n).toString();
        if (normPath(cmd).contains(exe)) {
            QJsonObject e;
            e.insert(QStringLiteral("runKey"), runKey);
            e.insert(QStringLiteral("valueName"), n);
            e.insert(QStringLiteral("command"), cmd);
            a.append(e);
        }
    }
    return a;
}

inline QJsonObject buildRecord()
{
    // An empty code would hand the unified app nothing to apply.
    static_assert(sizeof(TALQ_BRAND_ORG_CODE) > 1,
                  "brand_org_code.inc: type the organisation code between the quotes");

    QJsonObject writer;
    writer.insert(QStringLiteral("app"), QCoreApplication::applicationName());
    writer.insert(QStringLiteral("organization"), QCoreApplication::organizationName());
    writer.insert(QStringLiteral("version"), QStringLiteral(TALQ_VERSION));
    writer.insert(QStringLiteral("codename"), QStringLiteral(TALQ_VERSION_NAME));
    writer.insert(QStringLiteral("exe"), QDir::toNativeSeparators(QCoreApplication::applicationFilePath()));
    writer.insert(QStringLiteral("dir"), QDir::toNativeSeparators(QCoreApplication::applicationDirPath()));

    QJsonObject settings;
    settings.insert(QStringLiteral("format"), QStringLiteral("native"));
    settings.insert(QStringLiteral("path"), QSettings().fileName());

    QJsonObject r;
    r.insert(QStringLiteral("format"), kFormat);
    r.insert(QStringLiteral("kind"), QStringLiteral("talq-org-handoff"));
    r.insert(QStringLiteral("writer"), writer);
    r.insert(QStringLiteral("channel"), QStringLiteral(TALQ_BRAND_UPDATE_CHANNEL));
    r.insert(QStringLiteral("server"), QStringLiteral(TALQ_BRAND_SERVER_STR));
    r.insert(QStringLiteral("orgCode"), QString::fromUtf8(TALQ_BRAND_ORG_CODE).trimmed());
    r.insert(QStringLiteral("settings"), settings);
    r.insert(QStringLiteral("dataDir"), QDir::toNativeSeparators(
                 QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)));
    r.insert(QStringLiteral("cacheDir"), QDir::toNativeSeparators(
                 QStandardPaths::writableLocation(QStandardPaths::CacheLocation)));
    r.insert(QStringLiteral("install"), installFacts());
    r.insert(QStringLiteral("autostart"), autostartFacts());
    return r;
}

// Writes (or refreshes) the record. Never blocks on anything but a few registry
// reads and one small file write; failures are logged, never shown. The code
// itself is never logged.
inline bool writeRecord(const QString &path = recordPath())
{
    QJsonObject old;
    {
        QFile f(path);
        if (f.open(QIODevice::ReadOnly))
            old = QJsonDocument::fromJson(f.readAll()).object();
    }
    if (!old.value(QStringLiteral("consumedAt")).toString().isEmpty()) {
        qInfo() << "OrgHandoff: record already taken over by"
                << old.value(QStringLiteral("consumedBy")).toString() << "-- left as is";
        return true;
    }

    QJsonObject rec = buildRecord();
    QJsonObject oldCmp = old;
    oldCmp.remove(QStringLiteral("writtenAt"));
    if (oldCmp == rec)
        return true;   // unchanged since the last start
    rec.insert(QStringLiteral("writtenAt"),
               QDateTime::currentDateTimeUtc().toString(Qt::ISODate));

    if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
        qWarning() << "OrgHandoff: cannot create" << QFileInfo(path).absolutePath();
        return false;
    }
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) {
        qWarning() << "OrgHandoff: cannot write" << path << out.errorString();
        return false;
    }
    out.write(QJsonDocument(rec).toJson(QJsonDocument::Indented));
    if (!out.commit()) {
        qWarning() << "OrgHandoff: cannot commit" << path << out.errorString();
        return false;
    }
    qInfo() << "OrgHandoff: record written to" << QDir::toNativeSeparators(path);
    return true;
}

} // namespace talq::orghandoff

#endif // TALQ_BRANDED
