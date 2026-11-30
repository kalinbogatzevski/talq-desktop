#include "core/org/OrgKeys.h"

#include "core/org/InviteCode.h"
#include "core/org/OrgCrypto.h"
#include "core/org/OrgText.h"

namespace talq::org {

DerivedKeys deriveKeys(const QString &symbols16)
{
    if (symbols16.size() != kCodeSymbols)
        return {};
    for (QChar c : symbols16) {
        if (!isCrockfordSymbol(c))
            return {};
    }
    const QByteArray salt(kOrgSalt);
    // The symbols are ASCII, so Latin-1 gives the same bytes as the Android app.
    QByteArray k = pbkdf2Sha256(symbols16.toLatin1(), salt, kOrgIterations, 32);
    if (k.size() != 32)
        return {};
    DerivedKeys d;
    d.fileId = hmacSha256(k, salt + QByteArrayLiteral(" id")).left(16);
    d.aesKey = hmacSha256(k, salt + QByteArrayLiteral(" key"));
    wipeBytes(&k);
    if (!d.isValid())
        return {};
    return d;
}

QString brandFileName(const QByteArray &fileId)
{
    if (fileId.size() != 16)
        return QString();
    return lowerHex(fileId) + QStringLiteral(".bin");
}

QString keyIdOf(const QByteArray &publicKey32)
{
    const QByteArray digest = sha256(publicKey32);
    if (digest.size() != 32)
        return QString();
    return lowerHex(digest.left(4));
}

} // namespace talq::org
