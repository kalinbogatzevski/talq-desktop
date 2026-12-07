#pragma once

// HPB (signaling server) candidates beyond the one the user's own Nextcloud hands out.
//
// The generic build has NO built-in pool: the client only ever uses the server(s) the user's own
// Nextcloud hands out, and never phones home to any third-party infrastructure. With an
// organisation, its brand file's "hpb" pool is added (organisationPool below).

#include "core/AppSettings.h"
#include "core/org/BrandPayload.h"

#include <QStringList>
#include <QUrl>

namespace TalQHpb {
// The active organisation's "hpb" pool, only while signed in to that organisation's
// server: a signaling ticket from another server must not reach its HPBs.
inline QStringList organisationPool(const QString &accountServer)
{
    const talq::org::BrandPayload *p = TalQOrg::payload();
    if (!p || p->hpb.isEmpty())
        return {};
    const QString host = QUrl(accountServer).host();
    if (host.isEmpty() || host.compare(QUrl(p->server).host(), Qt::CaseInsensitive) != 0)
        return {};
    return p->hpb;
}
} // namespace TalQHpb
