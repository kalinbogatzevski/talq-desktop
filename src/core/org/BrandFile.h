#pragma once

// Brand file v1 (as in the Android app): "TQB1" + 12-byte nonce + AES-256-GCM
// (code key, aad "TQB1" + 16 id bytes) of the envelope + 16-byte tag. The Ed25519
// sig covers "talq-brand-v1" + key id + id bytes + payload, so a payload copied
// under another code fails. Every refusal is one nullopt, telling an attacker nothing.

#include "core/org/BrandPayload.h"
#include "core/org/OrgKeys.h"
#include "core/org/OrgSigningKeys.h"

#include <QByteArray>
#include <QHash>
#include <QString>
#include <QStringList>

#include <optional>

namespace talq::org {

inline constexpr char kBrandMagic[] = "TQB1";
inline constexpr int kBrandMagicSize = 4;
inline constexpr int kBrandNonceSize = 12;
inline constexpr int kBrandTagSize = 16;

// Base64 length of n bytes with padding.
constexpr int base64Length(int n) { return (n + 2) / 3 * 4; }

// {"v":1,"key":"xxxxxxxx","payload":"...","sig":"..."}
inline constexpr int kEnvelopeSize = int(sizeof(R"({"v":1,"key":"","payload":"","sig":""})") - 1) + 8
    + base64Length(kPayloadSize) + base64Length(64);
// Every brand file's length (the payload is padded, so all files are alike).
inline constexpr int kBrandFileSize = kBrandMagicSize + kBrandNonceSize + kEnvelopeSize + kBrandTagSize;
static_assert(kEnvelopeSize == 218590, "the v1 envelope is 218590 bytes");
static_assert(kBrandFileSize == 218622, "a v1 brand file is 218622 bytes");

// envelope = the decrypted envelope JSON: what gets stored, and re-verified at
// every start with openEnvelope().
struct OpenedBrand {
    BrandPayload payload;
    QByteArray envelope;
    QString keyId;
};

// The additional data of a code's file: the magic and its 16 id bytes.
QByteArray brandAad(const QByteArray &fileId);

// What the signature covers.
QByteArray brandSignedMessage(const QString &keyId, const QByteArray &fileId, const QByteArray &payload);

// Opens file with a code's keys and checks the owner's signature against
// trusted (key id -> raw 32-byte public key).
std::optional<OpenedBrand> openBrandFile(const QByteArray &file, const DerivedKeys &keys,
                                         const QHash<QString, QByteArray> &trusted = trustedSigningKeys());

// Checks a decrypted envelope for fileId's code: key id, signature, payload rules.
// Re-run at every start on the stored envelope.
std::optional<OpenedBrand> openEnvelope(const QByteArray &envelope, const QByteArray &fileId,
                                        const QHash<QString, QByteArray> &trusted = trustedSigningKeys());

// What a refreshed file does with the held brand (held == nullptr: the first file):
//   Accept       newer, same server and erp (a cti, hpb, updates, "entries", "logTo" or
//                "logRoom" change applies; a door the file adds is listed but not USED
//                until the user accepts it, see acceptedEntries below);
//   Same         the very same payload bytes;
//   Refuse       older, or the same issued with other bytes: an old file never returns;
//   HoldPending  newer with another server or erp: offered, never applied by itself.
enum class ReplayDecision { Accept, Same, Refuse, HoldPending };

ReplayDecision decideReplay(const BrandPayload *held, const BrandPayload &incoming);

// As above with an address change pending since pendingIssued: nothing at or below
// it is taken, so a re-served older file can neither re-point nor cancel the offer.
ReplayDecision decideReplay(const BrandPayload *held, const BrandPayload &incoming, qint64 pendingIssued);

// Whether the server or the ERP address differs: what makes decideReplay
// answer HoldPending.
bool addressChanged(const BrandPayload &held, const BrandPayload &incoming);

// "entries" (#185). Every door receives the app password, so a door is used only
// after the user has accepted it: no password goes to a new host before the user
// has seen the change, even with a stolen signing key (spec D6). Desktop records
// that consent as a list of accepted doors kept beside the stored brand
// (Organisation), instead of holding the whole refreshed file. Two reasons: nothing
// on desktop applies a held file, so a hold would also block every later cti, hpb
// or updates change; and an older build, which does not know the key, takes a file
// that adds a door, so after the upgrade only a record can tell which doors the
// user has seen. The record only narrows the signed list: a door is usable only
// when the active file lists it AND the record names it.
//
// The doors in fileEntries that record names, in the file's order. Hosts are compared
// whole (sameServer: host, port with 443 when none is written, and path), never by
// suffix: "the same domain" would need the Public Suffix List, which Qt has no public
// API for. A door that is taken away and later listed again needs a new tap.
QStringList acceptedEntries(const QStringList &fileEntries, const QStringList &record);

// The doors in fileEntries that record does not name. They stay listed but unused
// until the user accepts them.
QStringList entriesAwaitingTap(const QStringList &fileEntries, const QStringList &record);

// Whether a desktop-only address differs (cti, hpb, updates). Such a change is
// not held: decideReplay accepts it with the file.
bool desktopAddressChanged(const BrandPayload &held, const BrandPayload &incoming);

} // namespace talq::org
