#pragma once

// "Send debug log" (#193, Settings > General). Sends the log of this session, with the previous
// session's, into the user's own private group room with the organisation's receivers ("logTo"
// in its signed brand file), so no user ever sees another's room, messages or files. Only for an
// account on the organisation's server. Pure rules: DebugLogLogic.h. The room is hidden from its
// owner by ConversationListModel::setDebugRoomRule, which this pushes.
//
// One send: the account's whole room list (a fresh GET, never the model's hidden one); the stored
// room, then the user's own ones, the first with nobody but the user and the receivers in it (any
// other is passed over untouched, a stored one forgotten), else a new one. Only then is it stored,
// muted, call notifications off and archived for the sender (best effort), every receiver added
// (else the send fails), and the file built off the GUI thread and sent through
// MessageListModel::sendFileQuietly, the composer's own upload and share.

#include "core/DebugLogLogic.h"

#include <QObject>
#include <QString>
#include <QStringList>

class ApiClient;
class AuthManager;
class ConversationListModel;
class MessageListModel;
namespace talq::org { struct BrandPayload; }

class DebugLogSender : public QObject
{
    Q_OBJECT

public:
    DebugLogSender(ApiClient *api, AuthManager *auth, ConversationListModel *conversations,
                   MessageListModel *messages, QObject *parent = nullptr);

    // The button is there: signed in to the organisation's server, whose brand file names
    // receivers. Otherwise there is no button at all.
    bool available() const;
    bool isSending() const { return m_sending; }
    // "" until there is something to say, then "Sending…", "Sent." or "Couldn't send: <reason>".
    QString statusText() const { return m_status; }

    // Ignored while a send runs, or when not available. `note`: the user's own words on why (optional), posted as
    // the file's caption, so the receivers know what to look for; trimmed and cut to 2000 characters.
    void send(const QString &note = QString());
    // The last send ended with the file in the room (the note can be cleared).
    bool lastSent() const { return m_lastSent; }

    // Which room of this account is its own debug log, and so is not shown or announced.
    static talq::debuglog::HideRule hideRuleFor(const QString &server, const QString &userId);

signals:
    // available(), isSending() or statusText() may have changed.
    void changed();

private:
    QString m_note;
    bool m_lastSent = false;
    const talq::org::BrandPayload *payload() const;
    // The account is the organisation's and its brand file names receivers: the one test behind
    // both the button and the hiding.
    bool orgAccount() const;
    bool isReceiver() const;
    // Sign-in, account or organisation changed: the hide rule follows, a running send ends.
    void accountChanged();
    void pushHideRule();
    QString tokenKey() const;
    QString storedToken() const;
    void storeToken(const QString &token);
    // The stored room failed the check: forgotten, so its token hides it no more.
    void forgetToken();
    void tryRooms(QStringList candidates, quint64 gen);
    void createRoom(quint64 gen);
    void roomChosen(const QString &token, const QStringList &missing, quint64 gen);
    void addReceivers(const QString &token, QStringList missing, quint64 gen);
    void quietRoom(const QString &token);
    void buildAndUpload(const QString &token, quint64 gen);
    void onUploadFinished(const QString &id, bool ok, const QString &reason, bool noConnection);
    void succeed();
    void fail(const QString &reason);
    void stop();

    ApiClient *m_api;
    AuthManager *m_auth;
    ConversationListModel *m_conversations;
    MessageListModel *m_messages;
    quint64 m_gen = 0;        // a send's answers are dropped once it is over
    bool m_sending = false;
    QString m_status;
    QString m_accountKey;     // tokenKey() of the account the status belongs to
    QString m_filePath;       // the built file while it is being sent
    QString m_uploadId;       // its MessageListModel::sendFileQuietly id
};
