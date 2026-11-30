#pragma once

// The owner's brand signing keys, identical to the Android app's. Stored brands are
// re-verified at every start: retire a key only after its successor re-issued them.

#include <QByteArray>
#include <QHash>
#include <QString>

namespace talq::org {

// key id (keyIdOf) -> the raw 32-byte Ed25519 public key.
QHash<QString, QByteArray> trustedSigningKeys();

} // namespace talq::org
