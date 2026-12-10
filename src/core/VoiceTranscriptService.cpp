#include "core/VoiceTranscriptService.h"
#include "core/ApiClient.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QSettings>
#include <QTimer>

VoiceTranscriptService::VoiceTranscriptService(QObject *parent) : QObject(parent) {}

void VoiceTranscriptService::setApi(ApiClient *api)
{
    if (m_api == api) return;
    clear();
    m_api = api;
}

void VoiceTranscriptService::setAccount(const QString &userId)
{
    if (m_account == userId) return;
    clear();
    m_account = userId;
}

void VoiceTranscriptService::clear()
{
    ++m_generation;
    ++m_availabilitySerial;
    m_entries.clear();
    m_available = false;
    m_languages.clear();
    m_availabilityLoading = false;
    m_availabilitySince.invalidate();
    emit availabilityChanged(false);
}

VoiceTranscriptService::Lookup VoiceTranscriptService::lookup(const QString &id) const
{
    return m_entries.value(id).view;
}

void VoiceTranscriptService::refreshAvailability(bool force)
{
    if (!m_api || m_availabilityLoading) return;
    if (!force && m_availabilitySince.isValid() && m_availabilitySince.elapsed() < 10 * 60 * 1000)
        return;
    m_availabilityLoading = true;
    const quint64 gen = m_generation, serial = ++m_availabilitySerial;
    const QPointer<VoiceTranscriptService> guard(this);
    m_api->fetchTaskTypes([this, guard, gen, serial](bool ok, const QJsonObject &data, int) {
        if (!guard) return;
        if (gen != m_generation || serial != m_availabilitySerial) return;
        m_availabilityLoading = false;
        if (ok) m_availabilitySince.start();
        else m_availabilitySince.invalidate();
        const bool offered = ok && talq::transcript::offered(data);
        m_languages = offered ? talq::transcript::languages(data)
                              : QVector<talq::transcript::Language>{};
        if (m_available != offered) {
            m_available = offered;
            emit availabilityChanged(offered);
        }
    });
}

void VoiceTranscriptService::start(const QString &token, int messageId, qint64 fileId, bool again)
{
    if (!m_api || !m_available || token.isEmpty() || messageId <= 0 || fileId <= 0) return;
    const QString id = talq::transcript::customId(token, messageId);
    Entry &entry = m_entries[id];
    if (entry.view.state == State::Working && !entry.cancelWanted) return;
    if (again && entry.view.state != State::Done && !entry.view.hasResult) return;
    entry.cancelWanted = false;
    entry.view.state = State::Working;
    entry.view.taskId = 0;
    entry.view.reason.clear();
    entry.view.collapsed = false;
    entry.since.start();
    const quint64 serial = ++entry.serial, gen = m_generation;
    emit changed(id);

    // A cancelled POST may still be in flight. Its answer supplies the only task
    // ID; revive that flow instead of issuing a second non-idempotent POST.
    if (entry.scheduling) return;
    if (again) { schedule(id, fileId, serial); return; }
    const QPointer<VoiceTranscriptService> guard(this);
    m_api->findTasksByCustomId(QLatin1String(talq::transcript::kAppId), id,
        [this, guard, id, fileId, gen, serial](bool ok, const QJsonObject &data, int status) {
            if (!guard) return;
            if (gen != m_generation || !m_entries.contains(id) || m_entries[id].serial != serial) return;
            if (!ok) { fail(id, talq::transcript::failureFor(status, data), serial); return; }
            const auto task = talq::transcript::pickExisting(data.value(QStringLiteral("tasks")).toArray());
            if (task.id) acceptTask(id, task, serial);
            else schedule(id, fileId, serial);
        });
}

void VoiceTranscriptService::schedule(const QString &id, qint64 fileId, quint64 serial)
{
    if (!m_api || !m_entries.contains(id) || m_entries[id].serial != serial) return;
    Entry &entry = m_entries[id];
    entry.scheduling = true;
    const QString token = id.section(QLatin1Char('/'), 1, 1);
    const QString language = languageFor(token);
    const quint64 gen = m_generation;
    const QPointer<VoiceTranscriptService> guard(this);
    m_api->scheduleSpeechToText(fileId, QLatin1String(talq::transcript::kAppId), id, language,
        [this, guard, id, gen](bool ok, const QJsonObject &data, int status) {
            if (!guard) return;
            if (gen != m_generation || !m_entries.contains(id)) return;
            Entry &current = m_entries[id];
            current.scheduling = false;
            const quint64 serialNow = current.serial;
            const int taskId = data.value(QStringLiteral("task")).toObject().value(QStringLiteral("id")).toInt();
            if (current.cancelWanted) {
                if (taskId > 0 && m_api)
                    m_api->cancelTask(taskId, [](bool, const QJsonObject &, int) {});
                return;
            }
            if (!ok || taskId <= 0) {
                fail(id, talq::transcript::failureFor(status, data), serialNow);
                if (status == 412) refreshAvailability(true);
                return;
            }
            current.view.taskId = taskId;
            follow(id, taskId, serialNow);
        });
}

void VoiceTranscriptService::acceptTask(const QString &id, const talq::transcript::Task &task, quint64 serial)
{
    if (!m_entries.contains(id) || m_entries[id].serial != serial) return;
    Entry &entry = m_entries[id];
    entry.view.taskId = task.id;
    if (task.status == QLatin1String("STATUS_SUCCESSFUL")) {
        entry.view.text = task.text;
        entry.view.hasResult = true;
        entry.view.state = State::Done;
        entry.view.reason.clear();
        emit changed(id);
    } else if (talq::transcript::pending(task.status)) {
        follow(id, task.id, serial);
    } else if (task.status == QLatin1String("STATUS_FAILED")) {
        fail(id, task.userError.isEmpty() ? tr("Couldn't transcribe this voice message.") : task.userError, serial);
    } else if (task.status == QLatin1String("STATUS_CANCELLED")) {
        fail(id, tr("Transcription was cancelled."), serial);
    } else {
        fail(id, tr("Couldn't transcribe this voice message."), serial);
    }
}

void VoiceTranscriptService::follow(const QString &id, int taskId, quint64 serial)
{
    if (!m_api || !m_entries.contains(id) || m_entries[id].serial != serial) return;
    Entry &entry = m_entries[id];
    if (entry.since.isValid() && talq::transcript::pollDelayMs(entry.since.elapsed()) < 0) {
        fail(id, tr("Still not finished. Try again later."), serial);
        return;
    }
    const quint64 gen = m_generation;
    const QPointer<VoiceTranscriptService> guard(this);
    m_api->fetchTaskResult(taskId, [this, guard, id, taskId, gen, serial](bool ok, const QJsonObject &data, int status) {
        if (!guard) return;
        if (gen != m_generation || !m_entries.contains(id) || m_entries[id].serial != serial) return;
        if (!ok) { fail(id, talq::transcript::failureFor(status, data), serial); return; }
        const auto task = talq::transcript::parseTask(data.value(QStringLiteral("task")).toObject());
        if (!talq::transcript::pending(task.status)) { acceptTask(id, task, serial); return; }
        const int delay = talq::transcript::pollDelayMs(m_entries[id].since.elapsed());
        if (delay < 0) { fail(id, tr("Still not finished. Try again later."), serial); return; }
        QTimer::singleShot(delay, this, [this, id, taskId, gen, serial]() {
            if (gen == m_generation && m_entries.contains(id) && m_entries[id].serial == serial)
                follow(id, taskId, serial);
        });
    });
}

void VoiceTranscriptService::fail(const QString &id, const QString &reason, quint64 serial)
{
    if (!m_entries.contains(id) || m_entries[id].serial != serial) return;
    Entry &entry = m_entries[id];
    entry.view.state = State::Failed;
    entry.view.reason = reason;
    emit changed(id);
}

void VoiceTranscriptService::cancel(const QString &id)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end() || it->view.state != State::Working) return;
    const int taskId = it->view.taskId;
    it->cancelWanted = it->scheduling;
    ++it->serial;
    if (it->view.hasResult) {
        // "Transcribe again" cancelled: the transcript already shown stays.
        it->view.state = State::Done;
        it->view.taskId = 0;
        it->view.reason.clear();
    } else {
        it->view = {};
    }
    emit changed(id);
    if (taskId > 0 && m_api)
        m_api->cancelTask(taskId, [](bool, const QJsonObject &, int) {});
}

void VoiceTranscriptService::setCollapsed(const QString &id, bool collapsed)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end() || it->view.collapsed == collapsed) return;
    it->view.collapsed = collapsed;
    emit changed(id);
}

QString VoiceTranscriptService::settingsKey(const QString &token) const
{
    const QByteArray scope = (m_api ? m_api->serverUrl() : QString()).toUtf8()
        + '\0' + m_account.toUtf8() + '\0' + token.toUtf8();
    return QStringLiteral("Transcripts/language/")
        + QString::fromLatin1(QCryptographicHash::hash(scope, QCryptographicHash::Sha256).toHex());
}

bool VoiceTranscriptService::offersLanguage(const QString &value) const
{
    for (const auto &language : m_languages)
        if (language.value == value) return true;
    return false;
}

QString VoiceTranscriptService::languageName(const QString &value) const
{
    for (const auto &language : m_languages)
        if (language.value == value) return language.name;
    return value;
}

// The choice is kept on this PC in the store every install shares, per server,
// account and conversation. The key is a hash: a Talk token is case-sensitive and
// the Windows registry compares key names without case.
QString VoiceTranscriptService::languageFor(const QString &token) const
{
    const QString language = QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ"))
        .value(settingsKey(token)).toString();
    return offersLanguage(language) ? language : QString();
}

QStringList VoiceTranscriptService::recentLanguages() const
{
    const QStringList stored = QSettings(QStringLiteral("TalQ"), QStringLiteral("TalQ"))
        .value(settingsKey(QStringLiteral("/recent"))).toStringList();
    QStringList result;
    for (const QString &language : stored)
        if (offersLanguage(language) && !result.contains(language) && result.size() < 2)
            result.append(language);
    return result;
}

void VoiceTranscriptService::setLanguage(const QString &token, const QString &language)
{
    if (!language.isEmpty() && !offersLanguage(language)) return;
    QSettings settings(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    settings.setValue(settingsKey(token), language);
    if (!language.isEmpty()) {
        QStringList recent = recentLanguages();
        recent.removeAll(language);
        recent.prepend(language);
        while (recent.size() > 2) recent.removeLast();
        settings.setValue(settingsKey(QStringLiteral("/recent")), recent);
    }
}
