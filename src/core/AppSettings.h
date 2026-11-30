#pragma once

#include <QObject>
#include <QString>

// The in-app auto-updater has two compile-time channels. The branded
// distribution uses a private channel (endpoint + credentials supplied
// from the private build store). The generic / open-source build uses
// public GitHub Releases (kUseGithub=true): the GitHub API and repo are
// public, so there are no credentials and no private infrastructure in
// this source — only the public api.github.com endpoint.
namespace TalQUpdates {
#ifdef TALQ_BRANDED
    // The real endpoint + public-share credentials are NOT in the public
    // source. They live in the private branding store, which CMake puts on
    // the include path only for a branded build. A branded build without the
    // private store fails to compile — that's the intended contract.
    #include "brand_updates.inc"
    constexpr bool kUseGithub     = false;   // branded: private channel
    constexpr auto kGithubApi     = "";
    // "TalQ for your phone" (Settings > Account): kPhoneAppUrl comes from the
    // private store above and needs the user's own sign-in to open.
    constexpr auto kPhoneAppHint  = QT_TRANSLATE_NOOP("PhoneAppDialog",
        "Scan with your phone's camera, sign in, and tap the newest APK.");
#else
    // Open-source build: auto-update from public GitHub Releases. No
    // credentials, no private infrastructure — the GitHub API and the
    // public repo are not sensitive. An active organisation whose brand
    // file names an "updates" manifest is updated from that instead.
    constexpr bool kEnabled       = true;
    constexpr bool kUseGithub     = true;
    constexpr auto kGithubApi     =
        "https://api.github.com/repos/kalinbogatzevski/talq-desktop/releases/latest";
    constexpr auto kManifestUrl   = "";
    constexpr auto kAssetBaseUrl  = "";
    constexpr auto kShareToken    = "";
    constexpr auto kSharePassword = "";
    // "TalQ for your phone" (Settings > Account): the QR code's one link, the
    // Android app's public releases. Empty hides the entry.
    constexpr auto kPhoneAppUrl   =
        "https://github.com/kalinbogatzevski/talq-android/releases";   // newest first, pre-releases too
    constexpr auto kPhoneAppHint  = QT_TRANSLATE_NOOP("PhoneAppDialog",
        "Scan with your phone's camera and download the newest APK.");
#endif
}

#ifndef TALQ_BRANDED
#include <functional>

namespace talq::org { struct BrandPayload; }

// The active organisation, for code that test programs also link without
// Organisation.cpp. UpdateChecker.cpp sets the hooks in the app; unset means none.
namespace TalQOrg {
struct Hooks {
    const talq::org::BrandPayload *(*payload)() = nullptr;
    QMetaObject::Connection (*onChanged)(QObject *context, std::function<void()> slot) = nullptr;
};
inline Hooks hooks;

inline const talq::org::BrandPayload *payload()
{
    return hooks.payload ? hooks.payload() : nullptr;
}

// Connects slot to Organisation::changed; an invalid connection when there is no organisation.
inline QMetaObject::Connection onChanged(QObject *context, std::function<void()> slot)
{
    return hooks.onChanged ? hooks.onChanged(context, std::move(slot)) : QMetaObject::Connection();
}
} // namespace TalQOrg
#endif

class AppSettings : public QObject
{
    Q_OBJECT

public:
    explicit AppSettings(QObject *parent = nullptr);

    Q_INVOKABLE bool isAutoStart() const;
    Q_INVOKABLE void setAutoStart(bool enabled);
};
