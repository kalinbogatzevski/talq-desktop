#pragma once

// Out-of-the-box defaults for the inbound-call screen-pop.
//
// The build ships knowing nothing about any site's phone system, because it has no idea what a
// given site runs: the fields start empty and the feature stays dormant until someone fills them
// in, or an active organisation's brand file supplies them (below).
//
// These are DEFAULTS, never a lock. Whatever the user sets in Settings wins,
// and an explicit "off" is remembered: QSettings distinguishes "never set"
// from "set to false", so turning the feature off does not silently revert on
// the next launch.

#include "core/AppSettings.h"
#include "core/org/BrandPayload.h"

#include <QUrl>

namespace TalQCti {

// No endpoints, and the feature is off until configured.
// There is nothing sensitive here because there is nothing here at all.
constexpr auto kServerUrl        = "";
constexpr auto kErpBaseUrl       = "";
constexpr bool kEnabledByDefault = false;

// An active organisation's brand file supplies the defaults instead: its "cti"
// turns the feature on and names the call service, its "erp" the ERP base.
inline bool orgEnablesCti()
{
    const talq::org::BrandPayload *p = TalQOrg::payload();
    return p && !p->cti.isEmpty();
}

// "cti" is an https address; the call service is reached over wss at the same place.
inline QUrl orgServerUrl()
{
    const talq::org::BrandPayload *p = TalQOrg::payload();
    if (!p || p->cti.isEmpty())
        return QUrl();
    QUrl url(p->cti);
    url.setScheme(QStringLiteral("wss"));
    return url;
}

inline QUrl orgErpBaseUrl()
{
    const talq::org::BrandPayload *p = TalQOrg::payload();
    return p && !p->erp.isEmpty() ? QUrl(p->erp) : QUrl();
}

} // namespace TalQCti
