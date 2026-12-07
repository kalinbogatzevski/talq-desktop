#pragma once

#include <QStringList>
#include <QUrl>

namespace talq {

// Organisation nodes are used only where the server's own pool names them too.
// The server names none: no organisation node at all (the client then has no
// standalone signaling server, as before organisation pools existed). No
// organisation, or no host in common: the server's own pool.
// Keep the server's URL for a matching host, including its configured path.
inline QStringList allowedOrganisationHpbPool(const QStringList &server,
                                               const QStringList &organisation)
{
    if (server.isEmpty()) return {};
    if (organisation.isEmpty()) return server;

    QStringList common;
    for (const QString &url : server) {
        const QString host = QUrl(url).host();
        if (host.isEmpty()) continue;
        for (const QString &orgUrl : organisation) {
            if (host.compare(QUrl(orgUrl).host(), Qt::CaseInsensitive) == 0) {
                common << url;
                break;
            }
        }
    }
    return common.isEmpty() ? server : common;
}

} // namespace talq
