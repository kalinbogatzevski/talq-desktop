#pragma once

#include "models/ConversationListModel.h"

#include <QHash>
#include <QObject>
#include <QTimer>

#include <functional>
#include <memory>
#include <vector>

class ApiClient;
class AuthManager;
class PushClient;
class UserStatusManager;

/**
 * The signed-in accounts that are not on screen (core/Accounts.h). Each keeps its own connection: its chat list and
 * unread numbers, what is new in it, its presence, and who calls. Everything else (messages, calls themselves) is
 * done by the account on screen: a click on a popup, or Answer, changes to it.
 */
class BackgroundAccounts : public QObject
{
    Q_OBJECT
public:
    explicit BackgroundAccounts(AuthManager *active, QObject *parent = nullptr);
    ~BackgroundAccounts() override;

    // Starts what is missing and ends what is gone or is on screen now.
    void sync();
    // Its sign-in was made anew: from the beginning with the new one.
    void restart(const QString &slot);

    int unreadOf(const QString &slot) const;
    int totalUnread() const;
    // Its chat list and its connection, for the one list of all chats; null when it does not run.
    ConversationListModel *chatsOf(const QString &slot) const;
    ApiClient *apiOf(const QString &slot) const;
    // The server no longer takes its password: it has to sign in again.
    bool needsSignIn(const QString &slot) const;

    void setCountMutedChats(bool on);
    // The debug-log room an account must not announce (core/DebugLogSender.h).
    using HideRuleFor = std::function<talq::debuglog::HideRule(const QString &server, const QString &userId)>;
    void setHideRule(HideRuleFor rule) { m_hideRule = std::move(rule); }

    // The ring shown was declined here: this call does not ring again.
    void stopRinging();

signals:
    // Another account is on screen now; `chats` is the list it had here (null: none), valid only during the signal.
    void cameOnScreen(const ConversationListModel *chats);
    void changed();    // a number, or an account came, left or was refused
    // `account`: how it is called in a popup. Not sent in the account's own Do Not Disturb.
    void newUnread(ApiClient *api, const QString &slot, const QString &account, const QString &userId, const NewUnreadInfo &info);
    // Somebody calls. One ring at a time; ringEnded() when it stops for any reason but stopRinging().
    void ringing(const QString &slot, const QString &account, const QString &token, const QString &name, bool group, bool video);
    void ringEnded();
    // Rang here and nobody took it, on no device: the caller gave up, or it rang as long as TalQ rings.
    void callMissed(const QString &slot, const QString &account, const QString &token, const QString &name, bool group);

private:
    struct Running {
        QString slot;
        QString name;
        bool refused = false;
        int retryMs = 0;
        ApiClient *api = nullptr;
        AuthManager *auth = nullptr;
        ConversationListModel *chats = nullptr;
        PushClient *push = nullptr;
        UserStatusManager *status = nullptr;
        QObject *owner = nullptr;      // parent of them all
    };
    Running *find(const QString &slot) const;
    void start(const QString &slot, const QString &name);
    void end(Running &r);
    void goQuiet(Running &r);
    void dropRing(const Running &r);
    void onCall(const QString &slot, const QString &name, const QString &token, int flags);
    // Who is in the call now: somebody else and not this person themself, or it is no ring (any more).
    void checkRing();

    AuthManager *m_active;
    QString m_shown;             // the slot on screen at the last sync()
    std::vector<std::unique_ptr<Running>> m_running;
    HideRuleFor m_hideRule;
    bool m_countMuted = false;

    struct Ring { QString slot, token, name; bool group = false, video = false, shown = false; int checks = 0; };
    Ring m_ring;                 // token empty: none
    QTimer m_ringTimer;
};
