#pragma once

// Organisation-mode cryptography; OrgCrypto.cpp is the only core file using OpenSSL.
// Bad input gives false or empty; each failure clears the error queue Qt's TLS shares.

#include <QByteArray>

namespace talq::org {

// SHA-256 of data (32 bytes).
QByteArray sha256(const QByteArray &data);

// HMAC-SHA256 of data under key (32 bytes).
QByteArray hmacSha256(const QByteArray &key, const QByteArray &data);

// PBKDF2-HMAC-SHA256 of password: length bytes, empty on failure. Slow at the
// brand round count: never on the GUI thread.
QByteArray pbkdf2Sha256(const QByteArray &password, const QByteArray &salt, int iterations, int length);

// AES-256-GCM decryption with a 16-byte tag. True and *plain set only when it
// authenticates, else *plain is cleared. plain may be nullptr (verify only).
bool aes256GcmOpen(const QByteArray &key32, const QByteArray &nonce12, const QByteArray &aad,
                   const QByteArray &ciphertext, const QByteArray &tag16, QByteArray *plain);

// Whether signature64 is a valid Ed25519 signature of message under the raw
// 32-byte publicKey32; false for any failure. Note the order: message, then signature.
bool ed25519Verify(const QByteArray &publicKey32, const QByteArray &message, const QByteArray &signature64);

// Overwrites bytes (detached first, so the copy wiped is the one held) and
// empties it.
void wipeBytes(QByteArray *bytes);

} // namespace talq::org
