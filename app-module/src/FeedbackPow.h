#pragma once

// feedback-pow: the auth vector that gates the Feedback Desk's RLN membership allocator.
//
// It follows the auth_vector contract of logos-membership-allocation-crates (docs/auth-vectors.md):
// the allocator asks verify_auth, the requester's allocation client asks produce_auth, each with ONE
// JSON string, and the request is bound by (domain, auth_type, action digest, audience) the same
// way the built-in vectors bind it (section 4.1, with no extra evidence):
//
//   D      = "logos/auth/" || domain || "/" || auth_type
//   digest = sha256(D || action(32) || u8 len(audience) || audience)
//
// The evidence is a proof of work over that digest:
//
//   payload = 0x01 || nonce (8 bytes, big-endian)
//   work    = sha256(digest || nonce) must start with at least `bits` zero bits
//
// `bits` is the ALLOCATOR's price (its config); the requester never names it in the payload, so
// it cannot lower it. The nullifier is the action digest: one grant per (registry, commitment,
// rate), spent in the allocator's own nullifier store.
//
// Plain Qt Core, no Logos SDK, so the unit test links it alone.

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>

namespace feedbackpow {

inline constexpr const char* kAuthType = "feedback-pow";
inline constexpr quint8 kPayloadVersion = 0x01;
inline constexpr int kPayloadBytes = 9;
// Verifier floor and ceiling for config.bits: an operator typo can make the price high, never zero.
inline constexpr int kMinVerifyBits = 16;
inline constexpr int kMaxBits = 30;
inline constexpr int kDefaultProduceBits = 20;
inline constexpr int kDefaultPerHour = 6;
inline constexpr int kDefaultTotal = 100;

// In-memory caps of one verifier instance (the allocator's nullifier store is what stops replays).
// A repeat of an action already accepted is passed through uncounted: the allocator's nullifier
// store refuses it if it was spent, and lets an honest retry through if nothing was submitted.
// So replaying one valid payload cannot use up the caps.
struct Caps {
    QList<QDateTime> acceptedAt;
    qint64 acceptedTotal = 0;
    QSet<QByteArray> acceptedActions;
};

int leadingZeroBits(const QByteArray& hash);

// The binding digest (32 bytes), or an empty array with *why set.
QByteArray bindingDigest(const QString& domain, const QString& authType, const QByteArray& action,
                         const QByteArray& audience, QString* why);

// produce_auth: the reply object ({"payload_hex"} or {"error"}). maxMillis bounds the search.
QJsonObject produce(const QString& requestJson, qint64 maxMillis = 100000);

// verify_auth: the verdict object ({"ok":true,...}, {"ok":false,"reason"} or {"error"}).
// `now` is injectable for the cap tests.
QJsonObject verify(const QString& requestJson, Caps& caps,
                   const QDateTime& now = QDateTime::currentDateTimeUtc());

} // namespace feedbackpow
