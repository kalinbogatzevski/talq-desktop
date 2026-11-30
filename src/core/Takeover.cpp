#include "core/Takeover.h"

#include "core/AppSettings.h"
#include "core/InstanceProfile.h"
#include "core/Organisation.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QProcess>
#include <QSaveFile>
#include <QSettings>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#include <sddl.h>
#include <shlobj.h>
#endif

namespace {

constexpr qint64 kMaxRecordBytes = 64 * 1024;
constexpr int kMaxUninstallAttempts = 3;

const QString kRunKey = QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run");

#ifdef Q_OS_WIN
// This app's own uninstall entry. Inno escapes only "{{", so the AppId "{{...}}" in
// installer/talq-setup.iss gives a key name ending in "}}_is1".
const wchar_t kOwnUninstallKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{B7E2A6F4-3D14-4F2A-9B5E-0A1C8F4E2D31}}_is1";
#endif

// Progress, in this app's own settings; the record itself is only marked when the takeover is done.
const QString kSettingsCopied = QStringLiteral("takeover/settingsCopied");
const QString kDataCopied = QStringLiteral("takeover/dataCopied");
const QString kAutostartDone = QStringLiteral("takeover/autostartDone");
const QString kPinsDone = QStringLiteral("takeover/pinsDone");
const QString kUninstallPlanned = QStringLiteral("takeover/uninstallPlanned");
const QString kUninstallProgram = QStringLiteral("takeover/uninstallProgram");
const QString kUninstallArgs = QStringLiteral("takeover/uninstallArgs");
const QString kUninstallAttempts = QStringLiteral("takeover/uninstallAttempts");

// What the takeover uses from the record. The organisation code is not among it.
struct Facts {
    QString settingsPath;
    QString dataDir;
    QString writerExe;
    QString writerDir;
    QString uninstaller;
    QString quietUninstall;
    QJsonArray autostart;
    bool autostartListed = false;   // the record lists the branded Run values, possibly none
};

QString recordPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
         + QStringLiteral("/TalQ/org-handoff.json");
}

// Windows paths compare case-insensitively and with either slash.
QString normPath(const QString &p)
{
    QString s = QDir::cleanPath(QDir::fromNativeSeparators(p.trimmed()));
    while (s.endsWith(QLatin1Char('/')) && s.size() > 3)
        s.chop(1);
    return s.toLower();
}

bool samePath(const QString &a, const QString &b)
{
    return !a.trimmed().isEmpty() && normPath(a) == normPath(b);
}

// Strictly below dir; never below a drive root.
bool isInside(const QString &path, const QString &dir)
{
    return !dir.trimmed().isEmpty() && normPath(path).startsWith(normPath(dir) + QLatin1Char('/'));
}

bool inGroup(const QString &key, const QString &group)
{
    return key.compare(group, Qt::CaseInsensitive) == 0
        || key.startsWith(group + QLatin1Char('/'), Qt::CaseInsensitive);
}

bool sameCommand(const QString &a, const QString &b)
{
    return !a.trimmed().isEmpty() && a.trimmed().compare(b.trimmed(), Qt::CaseInsensitive) == 0;
}

// The record, format 1, without its organisation code; nullopt when absent or not a record.
std::optional<QJsonObject> readRecord()
{
    QFile f(recordPath());
    if (!f.open(QIODevice::ReadOnly))
        return std::nullopt;
    QByteArray raw = f.read(kMaxRecordBytes + 1);
    f.close();
    QJsonObject r;
    if (raw.size() <= kMaxRecordBytes)
        r = QJsonDocument::fromJson(raw).object();
    raw.fill('\0');
    r.remove(QStringLiteral("orgCode"));
    if (r.value(QStringLiteral("kind")).toString() != QLatin1String("talq-org-handoff")
        || r.value(QStringLiteral("format")).toInt() != 1)
        return std::nullopt;
    return r;
}

bool isConsumed(const QJsonObject &r)
{
    return !r.value(QStringLiteral("consumedAt")).toString().isEmpty();
}

Facts factsOf(const QJsonObject &r)
{
    const QJsonObject settings = r.value(QStringLiteral("settings")).toObject();
    const QJsonObject writer = r.value(QStringLiteral("writer")).toObject();
    const QJsonObject install = r.value(QStringLiteral("install")).toObject();
    Facts f;
    if (settings.value(QStringLiteral("format")).toString() == QLatin1String("native"))
        f.settingsPath = settings.value(QStringLiteral("path")).toString();
    f.dataDir = r.value(QStringLiteral("dataDir")).toString();
    f.writerExe = writer.value(QStringLiteral("exe")).toString();
    f.writerDir = writer.value(QStringLiteral("dir")).toString();
    f.uninstaller = install.value(QStringLiteral("uninstaller")).toString();
    f.quietUninstall = install.value(QStringLiteral("quietUninstallString")).toString();
    f.autostartListed = r.value(QStringLiteral("autostart")).isArray();
    f.autostart = r.value(QStringLiteral("autostart")).toArray();
    return f;
}

#ifdef Q_OS_WIN
// A string value under HKCU, read without creating the key; "" when absent.
QString hkcuString(const wchar_t *subKey, const wchar_t *name)
{
    wchar_t buf[1024] = {};
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, subKey, name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
        return QString();
    return QString::fromWCharArray(buf);
}
#endif

// This exe is the installed app: its uninstall entry names this folder and its uninstaller
// sits next to it. A build folder or a copied exe is not.
bool isInstalledApp()
{
#ifdef Q_OS_WIN
    const QString dir = QCoreApplication::applicationDirPath();
    return samePath(hkcuString(kOwnUninstallKey, L"InstallLocation"), dir)
        && !QDir(dir).entryList({QStringLiteral("unins*.exe")}, QDir::Files).isEmpty();
#else
    return false;
#endif
}

// ---- Phase 1: settings and data ---------------------------------------------------------------

#ifdef Q_OS_WIN
QString currentUserSid()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return QString();
    QString sid;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> buf(size);
    if (size > 0 && GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
        LPWSTR str = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(buf.data())->User.Sid, &str)) {
            sid = QString::fromWCharArray(str);
            LocalFree(str);
        }
    }
    CloseHandle(token);
    return sid;
}
#endif

// "Software\<org>\<app>" from a QSettings registry path under HKEY_CURRENT_USER, "" for anything else.
QString hkcuSubKey(QString path)
{
    path = path.trimmed();
    path.replace(QLatin1Char('/'), QLatin1Char('\\'));
    const QString root = QStringLiteral("HKEY_CURRENT_USER\\");
    while (path.startsWith(QLatin1Char('\\')))
        path.remove(0, 1);
    if (!path.startsWith(root, Qt::CaseInsensitive))
        return QString();
    const QStringList parts = path.mid(root.size()).split(QLatin1Char('\\'), Qt::SkipEmptyParts);
    if (parts.size() < 3 || parts.first().compare(QLatin1String("Software"), Qt::CaseInsensitive) != 0)
        return QString();
    return parts.join(QLatin1Char('\\'));
}

// The key as this process can read it. Side-by-side remaps HKCU, so the real one is under HKEY_USERS.
QString readableKey(const QString &subKey)
{
    if (!talq::profile::kSideBySide)
        return QStringLiteral("HKEY_CURRENT_USER\\") + subKey;
#ifdef Q_OS_WIN
    const QString sid = currentUserSid();
    if (!sid.isEmpty())
        return QStringLiteral("HKEY_USERS\\") + sid + QLatin1Char('\\') + subKey;
#endif
    return QString();
}

// Copies each key of the branded default scope that this app lacks; never overwrites.
// False when the branded key could not be reached and the copy should be tried again.
bool copySettings(const QString &recordedPath, QSettings &own)
{
    const QString sub = hkcuSubKey(recordedPath);
    if (sub.isEmpty() || sub.compare(hkcuSubKey(own.fileName()), Qt::CaseInsensitive) == 0) {
        qInfo() << "Takeover: settings: none to copy";
        return true;
    }
    const QString key = readableKey(sub);
    if (key.isEmpty()) {
        qWarning() << "Takeover: settings: the branded settings cannot be reached -- next start";
        return false;
    }
    QSettings from(key, QSettings::NativeFormat);
    const QStringList keys = from.allKeys();
    int copied = 0;
    for (const QString &k : keys) {
        // The theme in use lives in the shared settings, not in the branded copy.
        if (inGroup(k, QStringLiteral("Theme")) || inGroup(k, QStringLiteral("takeover")) || own.contains(k))
            continue;
        own.setValue(k, from.value(k));
        ++copied;
    }
    own.sync();
    qInfo() << "Takeover: settings: copied" << copied << "of" << keys.size() << "keys";
    return true;
}

// A consistent copy of a SQLite database that another process may hold open in WAL mode.
bool snapshotDatabase(const QString &from, const QString &to)
{
    const QString name = QStringLiteral("talq-takeover-snapshot");
    bool ok = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(from);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=3000"));
        if (db.open()) {
            QString target = QDir::toNativeSeparators(to);
            target.replace(QLatin1Char('\''), QStringLiteral("''"));
            QSqlQuery q(db);
            ok = q.exec(QStringLiteral("VACUUM INTO '") + target + QLatin1Char('\''));
            if (!ok)
                qWarning() << "Takeover: data: message cache copy failed:" << q.lastError().text();
        } else {
            qWarning() << "Takeover: data: message cache cannot be opened:" << db.lastError().text();
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    return ok;
}

void copyMessageCache(const QString &fromDir, const QString &toDir)
{
    const QString from = fromDir + QStringLiteral("/message_cache.db");
    const QString to = toDir + QStringLiteral("/message_cache.db");
    if (!QFileInfo::exists(from)) {
        qInfo() << "Takeover: data: no message cache to copy";
        return;
    }
    // Not next to a leftover -wal: SQLite would apply it to the copy.
    if (QFileInfo::exists(to) || QFileInfo::exists(to + QStringLiteral("-wal"))
        || QFileInfo::exists(to + QStringLiteral("-shm"))) {
        qInfo() << "Takeover: data: message cache already present";
        return;
    }
    const QString tmp = to + QStringLiteral(".takeover");
    QFile::remove(tmp);
    if (snapshotDatabase(from, tmp) && QFile::rename(tmp, to)) {
        qInfo() << "Takeover: data: message cache copied";
        return;
    }
    QFile::remove(tmp);
    qWarning() << "Takeover: data: message cache not copied";
}

bool copyFileAtomic(const QString &from, const QString &to)
{
    const QString tmp = to + QStringLiteral(".takeover");
    QFile::remove(tmp);
    if (QFile::copy(from, tmp) && QFile::rename(tmp, to))
        return true;
    QFile::remove(tmp);
    return false;
}

// Each folders file this app lacks, then its sync sidecar, so a failed copy never leaves a
// sidecar without its file.
void copyFolders(const QString &fromDir, const QString &toDir)
{
    const QDir from(fromDir + QStringLiteral("/folders"));
    const QString to = toDir + QStringLiteral("/folders/");
    const QString sidecar = QStringLiteral(".sync.json");
    int copied = 0;
    const QStringList files = from.entryList({QStringLiteral("*.json")}, QDir::Files | QDir::Hidden);
    for (const QString &file : files) {
        if (file.endsWith(sidecar, Qt::CaseInsensitive))
            continue;
        const QString scope = file.chopped(5);
        if (QFileInfo::exists(to + file) || QFileInfo::exists(to + scope + sidecar))
            continue;
        if (!QDir().mkpath(to) || !copyFileAtomic(from.filePath(file), to + file)) {
            qWarning() << "Takeover: data: a folders file was not copied";
            continue;
        }
        ++copied;
        if (QFileInfo::exists(from.filePath(scope + sidecar)))
            copyFileAtomic(from.filePath(scope + sidecar), to + scope + sidecar);
    }
    qInfo() << "Takeover: data: copied" << copied << "folders files";
}

void copyData(const QString &recordedDir)
{
    const QString from = QDir::fromNativeSeparators(recordedDir.trimmed());
    const QString to = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (from.isEmpty() || !QDir::isAbsolutePath(from) || !QFileInfo(from).isDir() || samePath(from, to)) {
        qInfo() << "Takeover: data: none to copy";
        return;
    }
    if (!QDir().mkpath(to)) {
        qWarning() << "Takeover: data: cannot create this app's data folder";
        return;
    }
    copyMessageCache(from, to);
    copyFolders(from, to);
}

void copyIn(const Facts &f, QSettings &own)
{
    if (!own.value(kSettingsCopied).toBool() && copySettings(f.settingsPath, own))
        own.setValue(kSettingsCopied, true);
    if (!own.value(kDataCopied).toBool()) {
        copyData(f.dataDir);
        own.setValue(kDataCopied, true);
    }
    own.sync();
}

// ---- Phase 2: autostart, pins, record, uninstall (normal build only) --------------------------

// Moves autostart from each recorded Run value still holding its command to this app; when the
// record lists none, the branded app did not start with Windows, so neither does this one.
void takeOverAutostart(const QJsonArray &entries, bool listed)
{
    QSettings run(kRunKey, QSettings::NativeFormat);
    QList<QPair<QString, QString>> live;
    int usable = 0;
    for (const QJsonValue &v : entries) {
        const QJsonObject e = v.toObject();
        const QString name = e.value(QStringLiteral("valueName")).toString();
        const QString command = e.value(QStringLiteral("command")).toString();
        if (e.value(QStringLiteral("runKey")).toString().compare(kRunKey, Qt::CaseInsensitive) != 0
            || name.isEmpty() || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')))
            continue;
        ++usable;
        if (sameCommand(run.value(name).toString(), command))
            live.append({name, command});
    }
    if (listed && usable == 0) {
        const QString installerValue = QLatin1Char('"')
            + QDir::toNativeSeparators(QCoreApplication::applicationFilePath()) + QLatin1Char('"');
        const bool remove = sameCommand(run.value(QCoreApplication::applicationName()).toString(),
                                        installerValue);
        if (remove)
            AppSettings().setAutoStart(false);
        qInfo() << "Takeover: autostart: branded autostart was off;"
                << (remove ? "own autostart off" : "own autostart left as it is");
        return;
    }
    if (live.isEmpty()) {
        qInfo() << "Takeover: autostart: no branded entry";
        return;
    }
    AppSettings own;
    if (!own.isAutoStart())
        own.setAutoStart(true);
    int removed = 0;
    for (const auto &[name, command] : live) {
        if (!sameCommand(run.value(name).toString(), command))
            continue;   // this app's own entry has the same name
        run.remove(name);
        ++removed;
    }
    run.sync();
    qInfo() << "Takeover: autostart: removed" << removed << "branded entries, own autostart on";
}

#ifdef Q_OS_WIN
// Points one shortcut at newExe when it targets oldExe. COM is already initialised by Qt.
bool retargetLink(const QString &lnk, const QString &oldExe, const QString &newExe)
{
    IShellLinkW *link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                reinterpret_cast<void **>(&link))))
        return false;
    bool done = false;
    IPersistFile *file = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void **>(&file)))) {
        const std::wstring path = QDir::toNativeSeparators(lnk).toStdWString();
        wchar_t target[MAX_PATH] = {};
        if (SUCCEEDED(file->Load(path.c_str(), STGM_READWRITE))
            && SUCCEEDED(link->GetPath(target, MAX_PATH, nullptr, 0))
            && samePath(QString::fromWCharArray(target), oldExe)) {
            const std::wstring exe = QDir::toNativeSeparators(newExe).toStdWString();
            const std::wstring dir = QDir::toNativeSeparators(QFileInfo(newExe).absolutePath()).toStdWString();
            done = SUCCEEDED(link->SetPath(exe.c_str()))
                && SUCCEEDED(link->SetWorkingDirectory(dir.c_str()))
                && SUCCEEDED(link->SetIconLocation(exe.c_str(), 0))
                && SUCCEEDED(file->Save(nullptr, TRUE));
        }
        file->Release();
    }
    link->Release();
    return done;
}
#endif

// Taskbar pins of the branded exe now start this one. Returns how many were changed.
int retargetPins(const QString &oldExe)
{
    int changed = 0;
#ifdef Q_OS_WIN
    const QString self = QCoreApplication::applicationFilePath();
    const QString appData = qEnvironmentVariable("APPDATA");
    if (oldExe.trimmed().isEmpty() || samePath(oldExe, self) || appData.isEmpty())
        return 0;
    const QDir pins(QDir::fromNativeSeparators(appData)
                    + QStringLiteral("/Microsoft/Internet Explorer/Quick Launch/User Pinned/TaskBar"));
    const QFileInfoList links = pins.entryInfoList({QStringLiteral("*.lnk")}, QDir::Files);
    for (const QFileInfo &fi : links)
        if (retargetLink(fi.absoluteFilePath(), oldExe, self))
            ++changed;
#else
    Q_UNUSED(oldExe)
#endif
    return changed;
}

// An Inno uninstaller inside the branded install folder, which must not hold this app.
bool isBrandedUninstaller(const QString &program, const QString &writerDir)
{
    const QFileInfo fi(program);
    const QString self = QCoreApplication::applicationDirPath();
    return fi.isAbsolute() && fi.isFile()
        && fi.fileName().startsWith(QLatin1String("unins"), Qt::CaseInsensitive)
        && fi.fileName().endsWith(QLatin1String(".exe"), Qt::CaseInsensitive)
        && isInside(program, writerDir)
        && !samePath(writerDir, self) && !isInside(self, writerDir);
}

// The uninstall command, program first; empty when nothing may be run.
QStringList uninstallCommand(const Facts &f)
{
    QStringList cmd = QProcess::splitCommand(f.quietUninstall);
    if (cmd.isEmpty() || !isBrandedUninstaller(cmd.first(), f.writerDir))
        cmd = QStringList{f.uninstaller, QStringLiteral("/VERYSILENT")};
    if (!isBrandedUninstaller(cmd.first(), f.writerDir))
        return {};
    cmd[0] = QDir::toNativeSeparators(cmd.first());
    // No message box and never a restart, whichever command it is.
    for (const char *flag : {"/SUPPRESSMSGBOXES", "/NORESTART"})
        if (!cmd.contains(QLatin1String(flag), Qt::CaseInsensitive))
            cmd << QLatin1String(flag);
    return cmd;
}

// Kept in this app's settings, since the record stops being read once it is marked.
void planUninstall(const Facts &f, QSettings &own)
{
    if (own.value(kUninstallPlanned).toBool())
        return;
    const QStringList cmd = uninstallCommand(f);
    if (!cmd.isEmpty()) {
        own.setValue(kUninstallProgram, cmd.first());
        own.setValue(kUninstallArgs, cmd.mid(1));
        own.setValue(kUninstallAttempts, 0);
    }
    own.setValue(kUninstallPlanned, true);
    own.sync();
    qInfo() << "Takeover: uninstall:" << (cmd.isEmpty() ? "no branded uninstaller to run" : "planned");
}

// One attempt per start, at most kMaxUninstallAttempts; never kills a process.
void attemptUninstall(QSettings &own)
{
    const QString program = own.value(kUninstallProgram).toString();
    if (program.isEmpty())
        return;
    const int tried = own.value(kUninstallAttempts, 0).toInt();
    const bool gone = !QFileInfo::exists(program);
    if (gone || tried >= kMaxUninstallAttempts) {
        if (gone)
            qInfo() << "Takeover: uninstall: the branded app is gone";
        else
            qWarning() << "Takeover: uninstall: given up after" << tried << "attempts";
        own.remove(kUninstallProgram);
        own.remove(kUninstallArgs);
        own.sync();
        return;
    }
    own.setValue(kUninstallAttempts, tried + 1);
    own.sync();
    // Started from the temp folder, so this process holds no handle in the folder being removed.
    const bool started = QProcess::startDetached(program, own.value(kUninstallArgs).toStringList(),
                                                 QDir::tempPath());
    qInfo() << "Takeover: uninstall: attempt" << tried + 1 << "of" << kMaxUninstallAttempts
            << (started ? "started" : "could not start");
}

// consumedAt and consumedBy set, the organisation code removed, every other field kept.
bool markConsumed()
{
    std::optional<QJsonObject> r = readRecord();
    if (!r)
        return false;
    if (isConsumed(*r))
        return true;
    r->insert(QStringLiteral("consumedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    r->insert(QStringLiteral("consumedBy"), QDir::toNativeSeparators(QCoreApplication::applicationFilePath()));
    QSaveFile out(recordPath());
    if (!out.open(QIODevice::WriteOnly))
        return false;
    out.write(QJsonDocument(*r).toJson(QJsonDocument::Indented));
    return out.commit();
}

void takeOver()
{
    const std::optional<QJsonObject> r = readRecord();
    if (!r || isConsumed(*r))
        return;
    const Facts f = factsOf(*r);
    QSettings own;
    own.setFallbacksEnabled(false);
    if (!own.value(kAutostartDone).toBool()) {
        takeOverAutostart(f.autostart, f.autostartListed);
        own.setValue(kAutostartDone, true);
    }
    if (!own.value(kPinsDone).toBool()) {
        qInfo() << "Takeover: pins: retargeted" << retargetPins(f.writerExe);
        own.setValue(kPinsDone, true);
    }
    planUninstall(f, own);
    if (!markConsumed()) {
        qWarning() << "Takeover: the record could not be marked -- next start";
        return;
    }
    qInfo() << "Takeover: record marked as taken over";
    attemptUninstall(own);
}

// Runs takeOver() once, as soon as the organisation is active.
void whenActive(Organisation &organisation)
{
    auto done = std::make_shared<bool>(false);
    auto conn = std::make_shared<QMetaObject::Connection>();
    auto tryNow = [&organisation, done, conn]() {
        if (*done || !organisation.isActive())
            return;
        *done = true;
        QObject::disconnect(*conn);
        takeOver();
    };
    *conn = QObject::connect(&organisation, &Organisation::changed, &organisation, tryNow);
    QTimer::singleShot(0, &organisation, tryNow);
}

} // namespace

namespace talq::takeover {

void runAtStart(Organisation &organisation)
{
    QSettings own;
    own.setFallbacksEnabled(false);
    const std::optional<QJsonObject> r = readRecord();
    // Autostart, pins and the uninstall only from the installed app, never from a build folder.
    if (!r || isConsumed(*r)) {
        if (!talq::profile::kSideBySide && own.contains(kUninstallProgram) && isInstalledApp())
            attemptUninstall(own);   // a retry, when one is pending
        return;
    }
    copyIn(factsOf(*r), own);
    if (talq::profile::kSideBySide)
        return;
    if (isInstalledApp())
        whenActive(organisation);
    else
        qInfo() << "Takeover: not the installed app -- autostart, pins and uninstall skipped";
}

} // namespace talq::takeover
