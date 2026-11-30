#include "core/org/OrgCrypto.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <climits>

namespace talq::org {

namespace {

const unsigned char *bytesOf(const QByteArray &b)
{
    return reinterpret_cast<const unsigned char *>(b.constData());
}

bool fitsInt(const QByteArray &b) { return b.size() <= INT_MAX; }

} // namespace

QByteArray sha256(const QByteArray &data)
{
    QByteArray out(32, '\0');
    unsigned int length = 0;
    if (EVP_Digest(data.constData(), size_t(data.size()), reinterpret_cast<unsigned char *>(out.data()),
                   &length, EVP_sha256(), nullptr) != 1
        || length != 32) {
        ERR_clear_error();
        return {};
    }
    return out;
}

QByteArray hmacSha256(const QByteArray &key, const QByteArray &data)
{
    if (!fitsInt(key))
        return {};
    QByteArray out(32, '\0');
    unsigned int length = 0;
    // HMAC() is the one-shot form; unlike HMAC_CTX it is not deprecated in 3.x.
    if (!HMAC(EVP_sha256(), key.constData(), int(key.size()), bytesOf(data), size_t(data.size()),
              reinterpret_cast<unsigned char *>(out.data()), &length)
        || length != 32) {
        ERR_clear_error();
        return {};
    }
    return out;
}

QByteArray pbkdf2Sha256(const QByteArray &password, const QByteArray &salt, int iterations, int length)
{
    if (iterations < 1 || length < 1 || !fitsInt(password) || !fitsInt(salt))
        return {};
    QByteArray out(length, '\0');
    if (PKCS5_PBKDF2_HMAC(password.constData(), int(password.size()), bytesOf(salt), int(salt.size()),
                          iterations, EVP_sha256(), length,
                          reinterpret_cast<unsigned char *>(out.data())) != 1) {
        wipeBytes(&out);
        ERR_clear_error();
        return {};
    }
    return out;
}

bool aes256GcmOpen(const QByteArray &key32, const QByteArray &nonce12, const QByteArray &aad,
                   const QByteArray &ciphertext, const QByteArray &tag16, QByteArray *plain)
{
    if (plain)
        plain->clear();
    if (key32.size() != 32 || nonce12.size() != 12 || tag16.size() != 16 || !fitsInt(aad)
        || !fitsInt(ciphertext))
        return false;

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        ERR_clear_error();
        return false;
    }
    QByteArray out(ciphertext.size(), '\0');
    int written = 0;
    int last = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1
        && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1
        && EVP_DecryptInit_ex(ctx, nullptr, nullptr, bytesOf(key32), bytesOf(nonce12)) == 1;
    if (ok && !aad.isEmpty()) {
        int ignored = 0;
        ok = EVP_DecryptUpdate(ctx, nullptr, &ignored, bytesOf(aad), int(aad.size())) == 1;
    }
    if (ok && !ciphertext.isEmpty()) {
        ok = EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char *>(out.data()), &written,
                               bytesOf(ciphertext), int(ciphertext.size())) == 1;
    }
    if (ok) {
        // The tag is set as its own buffer: OpenSSL never writes to it, the
        // const_cast is only for the generic ctrl signature.
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16,
                                 const_cast<char *>(tag16.constData())) == 1;
    }
    if (ok) {
        // Final is where the tag is compared; only a 1 means authentic.
        ok = EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char *>(out.data()) + written, &last) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok || written + last != ciphertext.size()) {
        wipeBytes(&out);   // unauthenticated plaintext never leaves
        ERR_clear_error();
        return false;
    }
    if (plain)
        *plain = out;
    return true;
}

bool ed25519Verify(const QByteArray &publicKey32, const QByteArray &message, const QByteArray &signature64)
{
    if (publicKey32.size() != 32 || signature64.size() != 64)
        return false;
    EVP_PKEY *key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, bytesOf(publicKey32), 32);
    if (!key) {
        ERR_clear_error();
        return false;
    }
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    bool ok = md != nullptr;
    // Ed25519 is one-shot: no digest is named, the message goes in whole.
    if (ok)
        ok = EVP_DigestVerifyInit(md, nullptr, nullptr, nullptr, key) == 1;
    if (ok)
        ok = EVP_DigestVerify(md, bytesOf(signature64), 64, bytesOf(message), size_t(message.size())) == 1;
    EVP_MD_CTX_free(md);
    EVP_PKEY_free(key);
    if (!ok)
        ERR_clear_error();
    return ok;
}

void wipeBytes(QByteArray *bytes)
{
    if (!bytes || bytes->isEmpty())
        return;
    bytes->detach();
    OPENSSL_cleanse(bytes->data(), size_t(bytes->size()));
    bytes->clear();
}

} // namespace talq::org
