#include "core/org/BrandFile.h"

#include "core/org/OrgCrypto.h"
#include "core/org/OrgJson.h"
#include "core/org/OrgLogin.h"
#include "core/org/OrgText.h"

namespace talq::org {

namespace {

constexpr int kEnvelopeDepth = 2;

bool namedIn(const QString &door, const QStringList &list)
{
    for (const QString &d : list) {
        if (sameServer(door, d))
            return true;
    }
    return false;
}

} // namespace

QByteArray brandAad(const QByteArray &fileId)
{
    return QByteArray(kBrandMagic) + fileId;
}

QByteArray brandSignedMessage(const QString &keyId, const QByteArray &fileId, const QByteArray &payload)
{
    return QByteArray(kOrgSalt) + keyId.toUtf8() + fileId + payload;
}

std::optional<OpenedBrand> openBrandFile(const QByteArray &file, const DerivedKeys &keys,
                                         const QHash<QString, QByteArray> &trusted)
{
    if (!keys.isValid())
        return std::nullopt;
    if (file.size() != kBrandFileSize)
        return std::nullopt;
    if (!file.startsWith(kBrandMagic))
        return std::nullopt;
    const QByteArray nonce = file.mid(kBrandMagicSize, kBrandNonceSize);
    const qsizetype sealedAt = kBrandMagicSize + kBrandNonceSize;
    const QByteArray ciphertext = file.mid(sealedAt, file.size() - sealedAt - kBrandTagSize);
    const QByteArray tag = file.right(kBrandTagSize);
    QByteArray envelope;
    if (!aes256GcmOpen(keys.aesKey, nonce, brandAad(keys.fileId), ciphertext, tag, &envelope))
        return std::nullopt;
    return openEnvelope(envelope, keys.fileId, trusted);
}

std::optional<OpenedBrand> openEnvelope(const QByteArray &envelope, const QByteArray &fileId,
                                        const QHash<QString, QByteArray> &trusted)
{
    if (envelope.size() != kEnvelopeSize || fileId.size() != 16)
        return std::nullopt;
    const auto text = decodeStrictUtf8(envelope);
    if (!text)
        return std::nullopt;
    if (jsonDeeperThan(*text, kEnvelopeDepth))
        return std::nullopt;
    const auto doc = parseStrictJson(*text, kEnvelopeDepth);
    if (!doc || doc->kind != JsonValue::Kind::Object)
        return std::nullopt;
    const JsonValue &o = *doc;

    // Exactly these four keys; the reader refuses repeats.
    if (o.keys.size() != 4 || !o.member(u"v") || !o.member(u"key") || !o.member(u"payload")
        || !o.member(u"sig"))
        return std::nullopt;
    // "v" is the number literal 1 and nothing else: not "1", 1.0, 1e0 or 01.
    const JsonValue *v = o.member(u"v");
    if (v->kind != JsonValue::Kind::Number || v->text != u"1")
        return std::nullopt;
    const JsonValue *key = o.member(u"key");
    if (!key->isString() || key->text.size() != 8 || !isLowerHex(key->text))
        return std::nullopt;
    const QString keyId = key->text;
    const QByteArray publicKey = trusted.value(keyId);
    if (publicKey.size() != 32)
        return std::nullopt;
    const JsonValue *payloadValue = o.member(u"payload");
    const JsonValue *sigValue = o.member(u"sig");
    if (!payloadValue->isString() || !sigValue->isString())
        return std::nullopt;
    const auto payload = decodeStrictBase64(payloadValue->text);
    if (!payload || payload->size() != kPayloadSize)
        return std::nullopt;
    const auto sig = decodeStrictBase64(sigValue->text);
    if (!sig || sig->size() != 64)
        return std::nullopt;
    if (!ed25519Verify(publicKey, brandSignedMessage(keyId, fileId, *payload), *sig))
        return std::nullopt;
    auto parsed = parseBrandPayload(*payload);
    if (!parsed)
        return std::nullopt;
    return OpenedBrand{std::move(*parsed), envelope, keyId};
}

ReplayDecision decideReplay(const BrandPayload *held, const BrandPayload &incoming)
{
    if (!held)
        return ReplayDecision::Accept;
    // Newer, or the very same bytes.
    if (incoming.issued < held->issued)
        return ReplayDecision::Refuse;
    if (incoming.raw == held->raw)
        return ReplayDecision::Same;
    if (incoming.issued == held->issued)
        return ReplayDecision::Refuse;
    if (addressChanged(*held, incoming))   // cti, hpb, updates, entries apply at once (signed); a new door waits: acceptedEntries
        return ReplayDecision::HoldPending;
    return ReplayDecision::Accept;
}

ReplayDecision decideReplay(const BrandPayload *held, const BrandPayload &incoming, qint64 pendingIssued)
{
    const ReplayDecision d = decideReplay(held, incoming);
    if ((d == ReplayDecision::Accept || d == ReplayDecision::HoldPending) && incoming.issued <= pendingIssued)
        return ReplayDecision::Refuse;
    return d;
}

bool addressChanged(const BrandPayload &held, const BrandPayload &incoming)
{
    return held.server != incoming.server || held.erp != incoming.erp;
}

QStringList acceptedEntries(const QStringList &fileEntries, const QStringList &record)
{
    QStringList out;
    for (const QString &e : fileEntries) {
        if (namedIn(e, record))
            out.append(e);
    }
    return out;
}

QStringList entriesAwaitingTap(const QStringList &fileEntries, const QStringList &record)
{
    QStringList out;
    for (const QString &e : fileEntries) {
        if (!namedIn(e, record))
            out.append(e);
    }
    return out;
}

bool desktopAddressChanged(const BrandPayload &held, const BrandPayload &incoming)
{
    return held.cti != incoming.cti || held.hpb != incoming.hpb || held.updates != incoming.updates;
}

} // namespace talq::org
