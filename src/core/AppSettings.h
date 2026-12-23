#pragma once

#include <QObject>
#include <QString>
#include <QStringList>

// The in-app auto-updater reads public GitHub Releases: the
// GitHub API and repo are public, so there are no credentials and no private
// infrastructure in this source, only the public api.github.com endpoint. Where
// GitHub does not work, an active organisation whose brand file names an
// "updates" manifest is updated from that.
namespace TalQUpdates {
    constexpr bool kEnabled       = true;
    constexpr auto kGithubApi     =
        "https://api.github.com/repos/kalinbogatzevski/talq-desktop/releases/latest";
    // "TalQ for your phone" (Settings > Account): the QR code's one link, the
    // Android app on Google Play. Empty hides the entry.
    constexpr auto kPhoneAppUrl   =
        "https://play.google.com/store/apps/details?id=io.github.kalinbogatzevski.talq";
    constexpr auto kPhoneAppHint  = QT_TRANSLATE_NOOP("PhoneAppDialog",
        "Scan with your phone's camera to get TalQ from Google Play.");
}

#include <functional>

namespace talq::org { struct BrandPayload; }

// The active organisation, for code that test programs also link without
// Organisation.cpp. UpdateChecker.cpp sets the hooks in the app; unset means none.
namespace TalQOrg {
struct Hooks {
    const talq::org::BrandPayload *(*payload)() = nullptr;
    QMetaObject::Connection (*onChanged)(QObject *context, std::function<void()> slot) = nullptr;
    QStringList (*entries)() = nullptr;
};
inline Hooks hooks;

inline const talq::org::BrandPayload *payload()
{
    return hooks.payload ? hooks.payload() : nullptr;
}

// The active organisation's doors ("entries", #185) that the user has accepted, in the
// file's order; empty when none. Only these may ever receive the app password.
inline QStringList entries()
{
    return hooks.entries ? hooks.entries() : QStringList();
}

// Connects slot to Organisation::changed; an invalid connection when there is no organisation.
inline QMetaObject::Connection onChanged(QObject *context, std::function<void()> slot)
{
    return hooks.onChanged ? hooks.onChanged(context, std::move(slot)) : QMetaObject::Connection();
}
} // namespace TalQOrg

class AppSettings : public QObject
{
    Q_OBJECT

public:
    explicit AppSettings(QObject *parent = nullptr);

    Q_INVOKABLE bool isAutoStart() const;
    Q_INVOKABLE void setAutoStart(bool enabled);
    // Silent updates before 1.9.4 switched autostart back on after it had been switched off in
    // Settings. Puts that choice back, once; later the installer keeps it by itself.
    void restoreAutoStartChoiceOnce();
};
