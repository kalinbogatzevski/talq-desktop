#include "core/DebugLogSender.h"

#include "core/ApiClient.h"
#include "core/AuthManager.h"
#include "core/DebugLogLogic.h"
#include "core/FolderLogic.h"
#include "core/Organisation.h"
#include "core/TalqLog.h"
#include "core/org/OrgLogin.h"
#include "models/ConversationListModel.h"
#include "models/MessageListModel.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QSysInfo>
#include <QtConcurrent>

namespace {

// What one build needs, taken on the GUI thread.
struct BuildInput {
    QString header;
    QString livePath;   // TalqLog::g_logPath
    QString outPath;
};

// The newest previous-session archive next to the live log ("<stem>_<yyyyMMdd_HHmmss>.log",
// LogArchive.h), "" when none.
QString newestArchive(const QString &livePath)
{
    if (livePath.isEmpty())
        return QString();
    const QFileInfo fi(livePath);
    const QDir dir(fi.absolutePath());
    const QString stem = fi.completeBaseName();
    const QRegularExpression re(QStringLiteral("\\A") + QRegularExpression::escape(stem)
                                + QStringLiteral("_\\d{8}_\\d{6}\\.log\\z"));
    const QStringList names = dir.entryList(QStringList() << stem + QStringLiteral("_*.log"),
                                            QDir::Files, QDir::Name);   // timestamped: oldest first
    for (qsizetype i = names.size() - 1; i >= 0; --i) {
        if (re.match(names.at(i)).hasMatch())
            return dir.absoluteFilePath(names.at(i));
    }
    return QString();
}

// At most the last max bytes of the file, from a line start when cut (cut is then true). Only
// what is there when it is opened: the live log keeps growing meanwhile. ok is false when the
// file cannot be read.
QByteArray tailOf(const QString &path, qint64 max, bool *ok, bool *cut)
{
    *ok = false;
    *cut = false;
    if (path.isEmpty())
        return QByteArray();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QByteArray();
    *ok = true;
    if (max <= 0)
        return QByteArray();
    const qint64 size = f.size();
    const qint64 from = qMax<qint64>(0, size - max);
    if (from > 0 && !f.seek(from)) {
        *ok = false;
        return QByteArray();
    }
    QByteArray bytes = f.read(size - from);
    *cut = from > 0;
    if (from > 0) {
        const qsizetype nl = bytes.indexOf('\n');
        bytes = nl < 0 ? QByteArray() : bytes.mid(nl + 1);
    }
    return bytes;
}

// The header, the newest previous-session archive, "===== this session =====", the live log.
// Over kMaxFileBytes the end is kept (the header stays). Runs off the GUI thread.
bool buildLogFile(const BuildInput &in)
{
    const QByteArray header = in.header.toUtf8();
    const QByteArray marker = QByteArrayLiteral("===== this session =====\n");
    const qint64 budget = talq::debuglog::kMaxFileBytes - header.size() - marker.size() - 1;
    bool liveOk = false;
    bool liveCut = false;
    const QByteArray live = tailOf(in.livePath, budget, &liveOk, &liveCut);
    // The previous session only when all of this one fits.
    bool archiveOk = false;
    bool archiveCut = false;
    QByteArray archive;
    if (!liveCut)
        archive = tailOf(newestArchive(in.livePath), budget - live.size(), &archiveOk, &archiveCut);
    if (!liveOk && !archiveOk)
        return false;
    if (!archive.isEmpty() && !archive.endsWith('\n'))
        archive.append('\n');

    QDir().mkpath(QFileInfo(in.outPath).absolutePath());
    QFile out(in.outPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const bool written = out.write(header) == header.size() && out.write(archive) == archive.size()
                      && out.write(marker) == marker.size() && out.write(live) == live.size();
    out.close();
    if (!written)
        QFile::remove(in.outPath);
    return written;
}

QString headerText(const QDateTime &now)
{
    return QStringLiteral("TalQ %1\nOS: %2 (%3 %4, %5)\nTime: %6\n\n")
        .arg(QCoreApplication::applicationVersion(), QSysInfo::prettyProductName(),
             QSysInfo::kernelType(), QSysInfo::kernelVersion(), QSysInfo::currentCpuArchitecture(),
             now.toOffsetFromUtc(now.offsetFromUtc()).toString(Qt::ISODate));
}

// Where built files wait for their upload; removed after it.
QString buildDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::TempLocation) + QStringLiteral("/talq-debug-log");
}

} // namespace

DebugLogSender::DebugLogSender(ApiClient *api, AuthManager *auth, ConversationListModel *conversations,
                               MessageListModel *messages, QObject *parent)
    : QObject(parent)
    , m_api(api)
    , m_auth(auth)
    , m_conversations(conversations)
    , m_messages(messages)
{
    // userInfoChanged comes before loggedInChanged on a sign-in, so the rule is in place for the
    // first room list.
    connect(m_auth, &AuthManager::userInfoChanged, this, &DebugLogSender::accountChanged);
    connect(m_auth, &AuthManager::loggedInChanged, this, &DebugLogSender::accountChanged);
    connect(m_auth, &AuthManager::serverUrlChanged, this, &DebugLogSender::accountChanged);
    if (Organisation *org = Organisation::instance())
        connect(org, &Organisation::changed, this, &DebugLogSender::accountChanged);
    connect(m_messages, &MessageListModel::quietFileSendFinished, this, &DebugLogSender::onUploadFinished);
    accountChanged();
}

const talq::org::BrandPayload *DebugLogSender::payload() const
{
    const Organisation *org = Organisation::instance();
    return org ? org->payload() : nullptr;
}

bool DebugLogSender::orgAccount() const
{
    const talq::org::BrandPayload *p = payload();
    return p && !p->logTo.isEmpty() && talq::org::sameServer(p->server, m_auth->serverUrl());
}

bool DebugLogSender::isReceiver() const
{
    const talq::org::BrandPayload *p = payload();
    return p && p->logTo.contains(m_auth->userId());
}

bool DebugLogSender::available() const
{
    return m_auth->isLoggedIn() && !m_auth->userId().isEmpty() && orgAccount();
}

void DebugLogSender::accountChanged()
{
    const QString key = available() ? tokenKey() : QString();
    if (key != m_accountKey) {
        // Another account, signed out, or no receivers any more: what was said belongs to the
        // last one, and a send for it stops.
        if (m_sending)
            stop();
        m_status.clear();
        m_accountKey = key;
    }
    pushHideRule();
    emit changed();
}

void DebugLogSender::pushHideRule()
{
    m_conversations->setDebugRoomRule(hideRuleFor(m_auth->serverUrl(), m_auth->userId()));
}

talq::debuglog::HideRule DebugLogSender::hideRuleFor(const QString &server, const QString &userId)
{
    talq::debuglog::HideRule rule;
    const Organisation *org = Organisation::instance();
    const talq::org::BrandPayload *p = org ? org->payload() : nullptr;
    if (p && !p->logTo.isEmpty() && talq::org::sameServer(p->server, server) && !userId.isEmpty()
        && !p->logTo.contains(userId)) {
        rule.active = true;
        rule.prefix = talq::debuglog::roomPrefix(p->logRoom);
        const QString key = talq::debuglog::roomTokenKey(talq::accountScopeKey(server, userId));
        rule.storedToken = key.isEmpty() ? QString() : QSettings().value(key).toString();
    }
    return rule;
}

QString DebugLogSender::tokenKey() const
{
    return talq::debuglog::roomTokenKey(talq::accountScopeKey(m_auth->serverUrl(), m_auth->userId()));
}

QString DebugLogSender::storedToken() const
{
    const QString key = tokenKey();
    return key.isEmpty() ? QString() : QSettings().value(key).toString();
}

void DebugLogSender::storeToken(const QString &token)
{
    const QString key = tokenKey();
    if (key.isEmpty() || storedToken() == token)
        return;
    QSettings().setValue(key, token);
    pushHideRule();
}

void DebugLogSender::forgetToken()
{
    const QString key = tokenKey();
    if (key.isEmpty() || storedToken().isEmpty())
        return;
    QSettings().remove(key);
    pushHideRule();
}

void DebugLogSender::send(const QString &note)
{
    if (m_sending || !available()) {
        emit changed();   // the dialog disabled its button on the click
        return;
    }
    m_note = note.trimmed().left(2000);
    m_lastSent = false;
    m_sending = true;
    m_status = tr("Sending…");
    const quint64 gen = ++m_gen;
    emit changed();
    qInfo() << "DebugLog: sending";

    QPointer<DebugLogSender> guard(this);
    m_api->getArray(QStringLiteral("apps/spreed/api/v4/room"),
                    [guard, gen](bool ok, const QJsonArray &rooms, int status) {
        if (!guard || gen != guard->m_gen)
            return;
        const talq::org::BrandPayload *p = guard->payload();
        if (!ok || !p) {
            guard->fail(status == 0 ? tr("no connection") : tr("the file could not be sent"));
            return;
        }
        guard->tryRooms(talq::debuglog::logRoomCandidates(rooms, guard->storedToken(),
                                                          talq::debuglog::roomPrefix(p->logRoom)),
                        gen);
    });
}

void DebugLogSender::tryRooms(QStringList candidates, quint64 gen)
{
    if (candidates.isEmpty()) {
        createRoom(gen);
        return;
    }
    const QString token = candidates.takeFirst();
    // Checked BEFORE anything is done to it: never post a log where anyone else can read it.
    m_api->fetchParticipants(token, this, [this, token, candidates, gen](bool ok, const QJsonArray &participants, const QString &) {
        if (gen != m_gen)
            return;
        const talq::org::BrandPayload *p = payload();
        if (!ok || !p) {
            fail(tr("the receiver could not be added"));
            return;
        }
        if (!talq::debuglog::onlyUserAndReceivers(p->logTo, m_auth->userId(), participants)) {
            // Passed over untouched (not stored, muted, archived or posted into).
            qInfo() << "DebugLog: a room with others in it passed over";
            if (token == storedToken())
                forgetToken();
            tryRooms(candidates, gen);
            return;
        }
        roomChosen(token, talq::debuglog::receiversToAdd(p->logTo, m_auth->userId(), participants), gen);
    });
}

void DebugLogSender::createRoom(quint64 gen)
{
    const talq::org::BrandPayload *p = payload();
    if (!p) {
        fail(tr("the receiver could not be added"));
        return;
    }
    QString who = m_auth->displayName();
    if (who.trimmed().isEmpty())
        who = m_auth->userId();
    // createRoom's path and body; the generic post because its answer carries the HTTP status,
    // and a 403 is a server that does not let this user make conversations.
    QJsonObject body;
    body[QStringLiteral("roomType")] = 2;
    body[QStringLiteral("roomName")] = talq::debuglog::roomName(p->logRoom, who);
    QPointer<DebugLogSender> guard(this);
    m_api->post(QStringLiteral("apps/spreed/api/v4/room"), body,
                [guard, gen](bool ok, const QJsonObject &data, int status) {
        if (!guard || gen != guard->m_gen)
            return;
        const QString token = ok ? data.value(QStringLiteral("token")).toString() : QString();
        if (token.isEmpty()) {
            guard->fail(status == 403 ? tr("this account may not create conversations")
                        : status == 0 ? tr("no connection")
                                      : tr("the file could not be sent"));
            return;
        }
        qInfo() << "DebugLog: room created";
        const talq::org::BrandPayload *org = guard->payload();
        if (!org) {
            guard->fail(tr("the receiver could not be added"));
            return;
        }
        // A new room holds only the user: nothing to check, every other receiver to add.
        QJsonObject self;
        self[QStringLiteral("actorType")] = QStringLiteral("users");
        self[QStringLiteral("actorId")] = guard->m_auth->userId();
        QJsonArray participants;
        participants.append(self);
        guard->roomChosen(token, talq::debuglog::receiversToAdd(org->logTo, guard->m_auth->userId(), participants),
                          gen);
    });
}

void DebugLogSender::roomChosen(const QString &token, const QStringList &missing, quint64 gen)
{
    // Only a room that passed the check, or a new one, is stored and quietened.
    storeToken(token);
    // A receiver's own room stays an ordinary one for them.
    if (!isReceiver())
        quietRoom(token);
    addReceivers(token, missing, gen);
}

void DebugLogSender::addReceivers(const QString &token, QStringList missing, quint64 gen)
{
    if (missing.isEmpty()) {
        buildAndUpload(token, gen);
        return;
    }
    const QString id = missing.takeFirst();
    // Never into a room nobody reads: one receiver that cannot be added fails the send.
    m_api->addRoomParticipant(token, id, this, [this, token, missing, gen](bool ok, const QString &) {
        if (gen != m_gen)
            return;
        if (!ok) {
            fail(tr("the receiver could not be added"));
            return;
        }
        addReceivers(token, missing, gen);
    }, QStringLiteral("users"));
}

void DebugLogSender::quietRoom(const QString &token)
{
    // All per user in Talk: the receivers keep a normal, notifying room. Every send, best effort.
    m_api->setNotificationLevel(token, 3);
    m_api->setNotificationCalls(token, false, nullptr);
    if (m_auth->capabilities().supportsArchivedConversations())
        m_api->setArchived(token, true);
}

void DebugLogSender::buildAndUpload(const QString &token, quint64 gen)
{
    const QDateTime now = QDateTime::currentDateTime();
    // Whatever an earlier run left behind (none of it is being sent: one send at a time).
    QDir dir(buildDir());
    for (const QString &old : dir.entryList(QStringList() << QStringLiteral("talq-log-*.log"), QDir::Files))
        dir.remove(old);
    BuildInput in;
    in.header = headerText(now);
    in.livePath = TalqLog::g_logPath;
    in.outPath = buildDir() + QLatin1Char('/') + talq::debuglog::logFileName(m_auth->userId(), now);

    auto *watch = new QFutureWatcher<bool>(this);
    connect(watch, &QFutureWatcher<bool>::finished, this, [this, watch, token, gen, path = in.outPath]() {
        const bool built = watch->result();
        watch->deleteLater();
        if (gen != m_gen) {
            QFile::remove(path);
            return;
        }
        if (!built) {
            fail(tr("the file could not be sent"));
            return;
        }
        m_filePath = path;
        m_uploadId = m_messages->sendFileQuietly(path, token, m_note);
        if (m_uploadId.isEmpty())
            fail(tr("the file could not be sent"));
    });
    watch->setFuture(QtConcurrent::run([in]() { return buildLogFile(in); }));
}

void DebugLogSender::onUploadFinished(const QString &id, bool ok, const QString &reason, bool noConnection)
{
    if (!m_sending || id.isEmpty() || id != m_uploadId)
        return;
    if (ok) {
        succeed();
        return;
    }
    // The engine's own sentence goes to the log; the line says it short.
    qInfo().noquote() << "DebugLog: upload failed:" << reason;
    fail(noConnection ? tr("no connection") : tr("the file could not be sent"));
}

void DebugLogSender::succeed()
{
    stop();
    m_lastSent = true;
    m_status = tr("Sent.");
    qInfo() << "DebugLog: sent";
    emit changed();
}

void DebugLogSender::fail(const QString &reason)
{
    stop();
    m_status = tr("Couldn't send: %1").arg(reason);
    qInfo().noquote() << "DebugLog: not sent:" << reason;
    emit changed();
}

void DebugLogSender::stop()
{
    ++m_gen;   // whatever of this send is still on its way is dropped
    m_sending = false;
    m_uploadId.clear();
    if (!m_filePath.isEmpty())
        QFile::remove(m_filePath);
    m_filePath.clear();
}
