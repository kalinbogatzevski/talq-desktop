#pragma once

// An invite code's brand file name and key (format v1, as in the Android app):
// K = PBKDF2-HMAC-SHA256(16 symbols, "talq-brand-v1", 200 000 rounds, 32 bytes),
// file id = HMAC(K, "talq-brand-v1 id")[0..16), AES key = HMAC(K, "talq-brand-v1 key").
// Changing the count or the salt means new codes for everyone.

#include <QByteArray>
#include <QString>

namespace talq::org {

inline constexpr int kOrgIterations = 200000;
inline constexpr char kOrgSalt[] = "talq-brand-v1";

// A code's brand file id (16 bytes) and AES-256 key. Never logged: no QDebug
// operator on purpose.
struct DerivedKeys {
    QByteArray fileId;
    QByteArray aesKey;
    bool isValid() const { return fileId.size() == 16 && aesKey.size() == 32; }
};

// Slow on purpose (PBKDF2): call it off the GUI thread. Invalid (empty) keys
// when symbols16 is not 16 canonical symbols.
DerivedKeys deriveKeys(const QString &symbols16);

// The brand file's name on the host: 32 lower-case hex + ".bin"; "" unless
// fileId is 16 bytes.
QString brandFileName(const QByteArray &fileId);

// A public key's id: the first 4 bytes of its SHA-256 as 8 lower-case hex.
QString keyIdOf(const QByteArray &publicKey32);

} // namespace talq::org
