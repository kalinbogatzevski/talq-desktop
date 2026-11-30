#include "core/org/OrgSigningKeys.h"

namespace talq::org {

QHash<QString, QByteArray> trustedSigningKeys()
{
    // Each id must be keyIdOf(key); org-check asserts it.
    static const QHash<QString, QByteArray> keys{
        // The owner's first key.
        {QStringLiteral("f299d387"),
         QByteArray::fromHex("e113e4060092b6a2df3fdd1e641cbfa55b985018cbb3c94105539c62d3ab8f7e")},
    };
    return keys;
}

} // namespace talq::org
