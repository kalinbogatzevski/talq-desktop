#pragma once

// Compile-time HPB (signaling server) pool for automatic nearest-server selection.
//
// Brand-aware, mirroring TalQUpdates in AppSettings.h:
//   - Branded build: the real regional pool lives in the PRIVATE branding store,
//     which CMake places on the include path only for a branded build. The client
//     augments the Nextcloud-assigned server with these and picks the nearest.
//   - Generic / open-source build: NO external pool. The client only ever uses the
//     server(s) the user's own Nextcloud hands out — it must never phone home to
//     any third-party infrastructure. kPool is empty (just the terminator). With an
//     organisation, its brand file's "hpb" pool is added (organisationPool below).
namespace TalQHpb {
#ifdef TALQ_BRANDED
    #include "brand_hpb_pool.inc"          // defines: static const char *const kPool[]
#else
    static const char *const kPool[] = { nullptr };
#endif
}

#ifndef TALQ_BRANDED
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
#endif
