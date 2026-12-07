#pragma once

// The organisation's other ways in to the account's Nextcloud ("entries", #185) as
// the account's entry list: home (the account's own server) first, then the doors,
// and the doors only while signed in to that organisation's server. The same gate
// as TalQHpb::organisationPool (HpbPool.h), but on host, port and path.
// Only the doors the user has accepted (TalQOrg::entries(), from Organisation): a
// door the brand file adds is listed but never used before the user's tap (spec D6).
//
// Inline, reading only the payload's fields and the hooks, so code that test programs
// link without the organisation sources (ApiClient.cpp) can use it.

#include "core/AppSettings.h"
#include "core/EntryPointPolicy.h"
#include "core/org/BrandPayload.h"

#include <QString>
#include <QStringList>

namespace TalQEntry {
// No organisation, or no accepted "entries" in its brand file: home alone, as today.
inline QStringList organisationEntryList(const QString &accountServer)
{
    const talq::org::BrandPayload *p = TalQOrg::payload();
    if (!p)
        return talq::entry::entryList(accountServer, QString(), QStringList());
    return talq::entry::entryList(accountServer, p->server, TalQOrg::entries());
}
} // namespace TalQEntry
