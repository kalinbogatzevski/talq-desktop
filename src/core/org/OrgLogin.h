#pragma once

// Signing in on an organisation's fixed server. Every address the Login Flow
// names must stay on that server, or it could send the password entry elsewhere.

#include <QString>

namespace talq::org {

// The Android app's address normalisation, kept apart from the desktop login's
// on purpose: canonicalOrgServer compares against this one.
QString normalizeServerUrl(const QString &input);

// Whether loginUrl and pollEndpoint are both https on fixed's host and port.
// Hosts fold A-Z only: stricter than a Unicode lowercase, never looser.
bool orgFlowAllowed(const QString &fixed, const QString &loginUrl, const QString &pollEndpoint);

// Whether two addresses name the same server: https, same host, port (443 when
// none is written) and path. Hosts fold A-Z only, as in orgFlowAllowed.
bool sameServer(const QString &a, const QString &b);

} // namespace talq::org
