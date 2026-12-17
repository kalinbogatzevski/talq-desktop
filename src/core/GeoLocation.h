#pragma once

#include <QRegularExpression>
#include <QString>

namespace talq {

// The OpenStreetMap page of a shared location's id, "geo:52.545051,13.374146" (what the
// server takes: spreed's ChatManager::GEO_LOCATION_VALIDATOR). Empty when it is no place on
// this earth: the server checks neither the range nor anything else about it.
inline QString geoMapUrl(const QString &id)
{
    static const QRegularExpression re(
        QStringLiteral("^geo:(-?[0-9]{1,2}(?:\\.[0-9]+)?),(-?[0-9]{1,3}(?:\\.[0-9]+)?)(?:,-?[0-9]+(?:\\.[0-9]+)?)?"
                       "(?:;crs=wgs84)?(?:;u=[0-9]+(?:\\.[0-9]+)?)?$"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch m = re.match(id);
    if (!m.hasMatch()) return {};
    const QString lat = m.captured(1), lon = m.captured(2);
    if (qAbs(lat.toDouble()) > 90.0 || qAbs(lon.toDouble()) > 180.0) return {};
    return QStringLiteral("https://www.openstreetmap.org/?mlat=%1&mlon=%2#map=17/%1/%2").arg(lat, lon);
}

// The link Message::fromJson puts under a shared location's name.
inline const QRegularExpression &geoMapLink()
{
    static const QRegularExpression re(QStringLiteral(
        "<br><a href=\"(https://www\\.openstreetmap\\.org/\\?mlat=[^\"]*)\">[^<]*</a>"));
    return re;
}

// For the clipboard and for forwarding: the address instead of the words "Open the map".
inline QString geoLinkAsAddress(QString html)
{
    return html.replace(geoMapLink(), QStringLiteral("<br>\\1"));
}

// For one-line previews: the place's name alone.
inline QString geoLinkDropped(QString html)
{
    return html.remove(geoMapLink());
}

} // namespace talq
