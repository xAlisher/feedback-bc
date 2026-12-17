#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <core/interface.h>
#include "FeedbackPow.h"

// feedback_core — the one native piece of the Feedback app: seals a feedback payload to the
// Feedback Desk's public key with libsodium crypto_box_seal (anonymous sender, recipient-only
// decryption), which is byte-compatible with the Desk's PyNaCl/tweetnacl. Everything else
// (the forms, delivery send) is pure QML in feedback_ui.
//
// Since 0.2.0 it is also both halves of the auth vector "feedback-pow", which gates the Feedback
// Desk's RLN membership allocator (membership_allocation_module on the Desk host):
//   - produce_auth (sender side, called by membership_allocation_client_module through
//     rln_module.register_membership's auth_provider) finds a proof of work over the request's
//     action digest;
//   - verify_auth (allocator side, authVerifiers {"feedback-pow": {"module": "feedback_core",
//     "config": {...}}}) checks it at the allocator's own price and caps.
// The work is the price of a membership; the allocator, not the requester, sets it.
class FeedbackCore : public QObject, public PluginInterface
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.logos.FeedbackCoreInterface" FILE "plugin_metadata.json")
    Q_INTERFACES(PluginInterface)

public:
    explicit FeedbackCore(QObject* parent = nullptr);
    ~FeedbackCore() override;

    QString name()    const override { return QStringLiteral("feedback_core"); }
    QString version() const override { return QStringLiteral("0.2.0"); }

    Q_INVOKABLE void initLogos(LogosAPI* api);

    // Seal a (validated) feedback payload JSON to the baked-in Desk public key.
    // Returns JSON: {"ok":true,"ciphertext_b64":"..."} or {"error":"..."}.
    // ciphertext_b64 is what the UI hands to delivery_module.send as the Waku payload.
    Q_INVOKABLE QString seal(const QString& payloadJson);

    // The Desk public key the UI seals to (for display / sanity only).
    Q_INVOKABLE QString deskPublicKey();

    // auth_vector producer for "feedback-pow". requestJson:
    // {"auth_type":"feedback-pow","domain","action_hex","args"?:{"bits"?,"audience"?}}
    // (args may be a string holding that object) -> {"payload_hex"} or {"error"}.
    Q_INVOKABLE QString produce_auth(const QString& requestJson);

    // auth_vector verifier for "feedback-pow". requestJson:
    // {"auth_type","payload_hex","domain","action_hex","config":{"bits","audience"?,"perHour"?,"total"?},"peer_id"?}
    // -> {"ok":true,"nullifier","identity","scheme"} | {"ok":false,"reason"} | {"error"}.
    Q_INVOKABLE QString verify_auth(const QString& requestJson);

signals:
    void eventResponse(const QString& eventName, const QVariantList& data);

private:
    bool m_sodiumReady = false;
    feedbackpow::Caps m_caps;  // verifier caps, in memory
};
