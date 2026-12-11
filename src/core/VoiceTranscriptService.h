#pragma once

// Transcribe a voice message -- the network half.
//
// All the reasoning lives in VoiceTranscriptLogic.h (pure). This owns the flows, one
// per message, keyed by customId, in memory only and per account: the server keeps
// every task for months, so a restart shows Transcribe again and the next tap finds
// the finished task by its customId instead of making a second one.
//
// lookup() is paint-safe and sends nothing. Every request starts from a tap (start,
// cancel) or from a conversation being opened (refreshAvailability), and every read
// and write of a flow's state happens here, on the GUI thread. Replies are guarded by
// a generation counter (clear() on an account change) and a per-flow serial (a
// cancel or a new tap makes the answers of the old one stale).
//
// The schedule POST is sent once and never again by itself: a second POST makes a
// second task. Its 401 is "the server cannot open this file" and is kept out of the
// entry layer's password check (EntryTransport.h kFileAccess401Attribute).

#include "core/VoiceTranscriptLogic.h"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QVector>

class ApiClient;

class VoiceTranscriptService : public QObject
{
    Q_OBJECT
public:
    enum class State { Idle, Working, Done, Failed };
    struct Lookup {
        State state = State::Idle;
        int taskId = 0;
        QString text;
        QString reason;
        bool collapsed = false;
        bool hasResult = false;  // a successful task may contain no speech
    };

    explicit VoiceTranscriptService(QObject *parent = nullptr);
    void setApi(ApiClient *api);
    void setAccount(const QString &userId);
    Lookup lookup(const QString &id) const;
    // `language` applies to this one message only (empty = Automatic, the server's
    // own detection): a conversation can be in several languages.
    void start(const QString &token, int messageId, qint64 fileId, bool again = false,
               const QString &language = QString());
    void cancel(const QString &id);
    void setCollapsed(const QString &id, bool collapsed);
    bool available() const { return m_available; }
    void refreshAvailability(bool force = false);
    // The provider's languages ({value, name}); empty when it offers no choice.
    QVector<talq::transcript::Language> availableLanguages() const { return m_languages; }
    QString languageName(const QString &value) const;
    // Up to two values chosen before, most recent first, that the server still offers.
    QStringList recentLanguages() const;
    // A language picked for one message goes first among the recent ones.
    void rememberLanguage(const QString &language);
    void clear();

signals:
    void changed(const QString &id);
    void availabilityChanged(bool available);

private:
    struct Entry {
        Lookup view;
        bool cancelWanted = false;
        bool scheduling = false;
        quint64 serial = 0;
        QElapsedTimer since;
        QString language;   // what this message's next schedule asks for; empty = Automatic
    };
    void schedule(const QString &id, qint64 fileId, quint64 serial);
    void follow(const QString &id, int taskId, quint64 serial);
    void acceptTask(const QString &id, const talq::transcript::Task &task, quint64 serial);
    void fail(const QString &id, const QString &reason, quint64 serial);
    QString settingsKey(const QString &token) const;
    bool offersLanguage(const QString &value) const;

    QPointer<ApiClient> m_api;
    QHash<QString, Entry> m_entries;
    QString m_account;
    QVector<talq::transcript::Language> m_languages;
    bool m_available = false;
    bool m_availabilityLoading = false;
    QElapsedTimer m_availabilitySince;
    quint64 m_generation = 0;
    quint64 m_availabilitySerial = 0;
};
