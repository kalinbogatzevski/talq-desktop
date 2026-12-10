#pragma once

// Transcribe a voice message -- the pure half.
//
// The text comes from Nextcloud's TaskProcessing API (core:audio2text), never from
// Talk: the server offers the task type when an administrator has set up a
// speech-to-text provider, and every request is an OCS call with the account's own
// credentials. Each user runs and owns their own task; `customId` names the message
// ("voice/<token>/<message id>"), so any device of the same user finds the same task.
//
//   * offered        GET taskprocessing/tasktypes lists core:audio2text. `types` comes
//                    back as [] when nothing is offered, and toObject() of an array is
//                    empty, which reads as "not offered".
//   * languages      the provider's optional `language` input: a list of {name, value}
//                    (TaskProcessing's ShapeEnumValue). "detect_language" is left out:
//                    Automatic is sent as no language at all.
//   * pickExisting   of the tasks found for a customId, the newest SUCCESSFUL one, else
//                    the newest that is still waiting or running.
//   * pollDelayMs    2 s for the first 30 s, 5 s up to 2 min, then 15 s; -1 after 15 min.
//   * failureFor     the one-line reason for an HTTP refusal. A 401 here is the server
//                    saying it cannot open the FILE, never that the password is refused.
//
// The network half is VoiceTranscriptService; ChatPainter draws the control and the
// text. Nothing here touches a widget or a socket.

#include <QJsonArray>
#include <QJsonObject>
#include <QCoreApplication>
#include <QString>
#include <QStringList>
#include <QVector>

namespace talq::transcript {

inline constexpr auto kAppId = "talq";
inline constexpr auto kTaskType = "core:audio2text";

struct Task {
    int id = 0;
    QString status;
    QString text;
    QString userError;
};

// One choice of the provider's `language` input: `value` is sent, `name` is shown.
struct Language {
    QString value;
    QString name;
};

inline QString customId(const QString &token, int messageId)
{
    return QStringLiteral("voice/") + token + QLatin1Char('/') + QString::number(messageId);
}

inline bool offered(const QJsonObject &data)
{
    return data.value(QStringLiteral("types")).toObject().contains(QLatin1String(kTaskType));
}

inline QVector<Language> languages(const QJsonObject &data)
{
    QVector<Language> result;
    const QJsonArray values = data.value(QStringLiteral("types")).toObject()
        .value(QLatin1String(kTaskType)).toObject()
        .value(QStringLiteral("optionalInputShapeEnumValues")).toObject()
        .value(QStringLiteral("language")).toArray();
    for (const auto &entry : values) {
        Language language;
        if (entry.isObject()) {
            const QJsonObject o = entry.toObject();
            language.value = o.value(QStringLiteral("value")).toString();
            language.name = o.value(QStringLiteral("name")).toString().simplified();
        } else {
            language.value = entry.toString();   // a bare value, as a fallback
        }
        if (language.value.isEmpty() || language.value == QLatin1String("detect_language"))
            continue;
        if (language.name.isEmpty())
            language.name = language.value;
        bool seen = false;
        for (const Language &l : result)
            seen = seen || l.value == language.value;
        if (!seen)
            result.append(language);
    }
    return result;
}

inline Task parseTask(const QJsonObject &json)
{
    return {json.value(QStringLiteral("id")).toInt(),
            json.value(QStringLiteral("status")).toString(),
            json.value(QStringLiteral("output")).toObject().value(QStringLiteral("output")).toString(),
            json.value(QStringLiteral("userFacingErrorMessage")).toString()};
}

inline bool pending(const QString &status)
{
    return status == QLatin1String("STATUS_SCHEDULED")
        || status == QLatin1String("STATUS_RUNNING")
        || status == QLatin1String("STATUS_UNKNOWN");
}

inline Task pickExisting(const QJsonArray &tasks)
{
    Task bestSuccess, bestPending;
    for (const auto &value : tasks) {
        const Task task = parseTask(value.toObject());
        if (task.id <= 0) continue;
        if (task.status == QLatin1String("STATUS_SUCCESSFUL") && task.id > bestSuccess.id)
            bestSuccess = task;
        else if (pending(task.status) && task.id > bestPending.id)
            bestPending = task;
    }
    return bestSuccess.id ? bestSuccess : bestPending;
}

inline int pollDelayMs(qint64 elapsedMs)
{
    if (elapsedMs >= 15 * 60 * 1000) return -1;
    if (elapsedMs < 30 * 1000) return 2000;
    if (elapsedMs < 2 * 60 * 1000) return 5000;
    return 15000;
}

inline QString failureFor(int status, const QJsonObject &)
{
    switch (status) {
    case 0: return QCoreApplication::translate("VoiceTranscriptService", "Couldn't reach the server.");
    case 400: return QCoreApplication::translate("VoiceTranscriptService", "The server couldn't read this voice message.");
    case 401: return QCoreApplication::translate("VoiceTranscriptService", "The server couldn't open this voice message's file.");
    case 412: return QCoreApplication::translate("VoiceTranscriptService", "Transcription isn't available on this server.");
    case 429: return QCoreApplication::translate("VoiceTranscriptService", "Too many transcriptions at once. Try again in a minute.");
    default: return QCoreApplication::translate("VoiceTranscriptService", "Couldn't transcribe this voice message.");
    }
}

} // namespace talq::transcript
