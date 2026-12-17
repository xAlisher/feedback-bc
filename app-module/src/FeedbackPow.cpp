#include "FeedbackPow.h"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonValue>

namespace feedbackpow {

namespace {

QJsonObject error(const QString& e)
{
    QJsonObject o;
    o["error"] = e;
    return o;
}

QJsonObject refuse(const QString& reason)
{
    QJsonObject o;
    o["ok"] = false;
    o["reason"] = reason;
    return o;
}

bool validDomain(const QString& d)
{
    const QByteArray b = d.toUtf8();
    if (b.isEmpty() || b.size() > 64)
        return false;
    for (char c : b) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

// 64 hex characters, one optional leading 0x/0X, either case -> 32 bytes; empty on failure.
QByteArray parseAction(QString hex)
{
    if (hex.startsWith(QLatin1String("0x")) || hex.startsWith(QLatin1String("0X")))
        hex = hex.mid(2);
    if (hex.size() != 64)
        return {};
    for (QChar c : hex) {
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9')) || (c >= QLatin1Char('a') && c <= QLatin1Char('f'))
              || (c >= QLatin1Char('A') && c <= QLatin1Char('F'))))
            return {};
    }
    return QByteArray::fromHex(hex.toLatin1());
}

bool parseObject(const QString& json, QJsonObject* out)
{
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return false;
    *out = doc.object();
    return true;
}

// An optional integer field: absent -> fallback; present but not a whole number -> false.
bool intField(const QJsonObject& o, const char* key, int fallback, int* out)
{
    const QJsonValue v = o.value(QLatin1String(key));
    if (v.isUndefined() || v.isNull()) {
        *out = fallback;
        return true;
    }
    if (!v.isDouble())
        return false;
    const double d = v.toDouble();
    if (d != static_cast<double>(static_cast<qint64>(d)) || d < -2147483647.0 || d > 2147483647.0)
        return false;
    *out = static_cast<int>(d);
    return true;
}

QByteArray work(const QByteArray& digest, quint64 nonce)
{
    QByteArray buf = digest;
    for (int i = 7; i >= 0; --i)
        buf.append(static_cast<char>((nonce >> (8 * i)) & 0xff));
    return QCryptographicHash::hash(buf, QCryptographicHash::Sha256);
}

} // namespace

int leadingZeroBits(const QByteArray& hash)
{
    int bits = 0;
    for (char ch : hash) {
        const auto b = static_cast<quint8>(ch);
        if (b == 0) {
            bits += 8;
            continue;
        }
        for (int i = 7; i >= 0; --i) {
            if (b & (1u << i))
                return bits;
            ++bits;
        }
    }
    return bits;
}

QByteArray bindingDigest(const QString& domain, const QString& authType, const QByteArray& action,
                         const QByteArray& audience, QString* why)
{
    if (!validDomain(domain)) {
        *why = QStringLiteral("domain \"%1\": expected 1 to 64 bytes of [a-z0-9-]").arg(domain);
        return {};
    }
    if (action.size() != 32) {
        *why = QStringLiteral("action must be 32 bytes, got %1").arg(action.size());
        return {};
    }
    if (audience.size() > 255) {
        *why = QStringLiteral("audience: at most 255 bytes");
        return {};
    }
    QByteArray d = QByteArrayLiteral("logos/auth/") + domain.toUtf8() + '/' + authType.toUtf8();
    d += action;
    d.append(static_cast<char>(audience.size()));
    d += audience;
    return QCryptographicHash::hash(d, QCryptographicHash::Sha256);
}

QJsonObject produce(const QString& requestJson, qint64 maxMillis)
{
    QJsonObject req;
    if (!parseObject(requestJson, &req))
        return error(QStringLiteral("produce_auth args: expected a JSON object"));
    const QString authType = req.value(QLatin1String("auth_type")).toString();
    if (authType != QLatin1String(kAuthType))
        return error(QStringLiteral("unknown auth_type '%1': feedback_core produces only %2").arg(authType, kAuthType));
    const QString domain = req.value(QLatin1String("domain")).toString();
    const QByteArray action = parseAction(req.value(QLatin1String("action_hex")).toString());
    if (action.isEmpty())
        return error(QStringLiteral("action_hex: expected 64 hex chars (32 bytes)"));

    // args: absent, an object, or a string holding one (the contract forwards it verbatim).
    QJsonObject args;
    const QJsonValue a = req.value(QLatin1String("args"));
    if (a.isObject()) {
        args = a.toObject();
    } else if (a.isString()) {
        if (!a.toString().isEmpty() && !parseObject(a.toString(), &args))
            return error(QStringLiteral("produce_auth args: args must be a JSON object"));
    } else if (!a.isUndefined() && !a.isNull()) {
        return error(QStringLiteral("produce_auth args: args must be a JSON object"));
    }
    int bits = 0;
    if (!intField(args, "bits", kDefaultProduceBits, &bits) || bits < 1 || bits > kMaxBits)
        return error(QStringLiteral("args.bits: an integer from 1 to %1").arg(kMaxBits));
    const QJsonValue aud = args.value(QLatin1String("audience"));
    if (!aud.isUndefined() && !aud.isNull() && !aud.isString())
        return error(QStringLiteral("args.audience: a string"));
    const QByteArray audience = aud.toString().toUtf8();

    QString why;
    const QByteArray digest = bindingDigest(domain, authType, action, audience, &why);
    if (digest.isEmpty())
        return error(why);

    QElapsedTimer t;
    t.start();
    for (quint64 nonce = 0;; ++nonce) {
        if (leadingZeroBits(work(digest, nonce)) >= bits) {
            QByteArray payload;
            payload.append(static_cast<char>(kPayloadVersion));
            for (int i = 7; i >= 0; --i)
                payload.append(static_cast<char>((nonce >> (8 * i)) & 0xff));
            QJsonObject o;
            o["payload_hex"] = QString::fromLatin1(payload.toHex());
            return o;
        }
        if ((nonce & 0xffff) == 0xffff && t.elapsed() > maxMillis)
            return error(QStringLiteral("no proof of work at %1 bits within %2 ms").arg(bits).arg(maxMillis));
    }
}

QJsonObject verify(const QString& requestJson, Caps& caps, const QDateTime& now)
{
    // Requests and operator config that are malformed are errors (the allocator refuses on any
    // error: fail closed). What the requester supplied, if wrong, is a refusal.
    QJsonObject req;
    if (!parseObject(requestJson, &req))
        return error(QStringLiteral("verify_auth args: expected a JSON object"));
    const QString authType = req.value(QLatin1String("auth_type")).toString();
    if (authType != QLatin1String(kAuthType))
        return error(QStringLiteral("unknown auth_type '%1': feedback_core verifies only %2").arg(authType, kAuthType));
    const QString domain = req.value(QLatin1String("domain")).toString();
    if (!validDomain(domain))
        return error(QStringLiteral("domain \"%1\": expected 1 to 64 bytes of [a-z0-9-]").arg(domain));

    const QJsonValue cfgV = req.value(QLatin1String("config"));
    if (!cfgV.isObject())
        return error(QStringLiteral("config: the allocator must set {\"bits\":N} for %1").arg(kAuthType));
    const QJsonObject cfg = cfgV.toObject();
    int bits = 0;
    if (!cfg.contains(QLatin1String("bits")) || !intField(cfg, "bits", 0, &bits) || bits < kMinVerifyBits
        || bits > kMaxBits)
        return error(QStringLiteral("config.bits: an integer from %1 to %2 is required").arg(kMinVerifyBits).arg(kMaxBits));
    int perHour = 0;
    int total = 0;
    if (!intField(cfg, "perHour", kDefaultPerHour, &perHour) || perHour < 1)
        return error(QStringLiteral("config.perHour: a positive integer"));
    if (!intField(cfg, "total", kDefaultTotal, &total) || total < 1)
        return error(QStringLiteral("config.total: a positive integer"));
    const QJsonValue aud = cfg.value(QLatin1String("audience"));
    if (!aud.isUndefined() && !aud.isNull() && !aud.isString())
        return error(QStringLiteral("config.audience: a string"));
    const QByteArray audience = aud.toString().toUtf8();

    const QByteArray action = parseAction(req.value(QLatin1String("action_hex")).toString());
    if (action.isEmpty())
        return refuse(QStringLiteral("action hex: expected 64 hex chars (32 bytes)"));

    const QString payloadHex = req.value(QLatin1String("payload_hex")).toString();
    const QByteArray payload = QByteArray::fromHex(payloadHex.toLatin1());
    if (payloadHex.size() != kPayloadBytes * 2 || payload.size() != kPayloadBytes
        || QString::fromLatin1(payload.toHex()) != payloadHex.toLower())
        return refuse(QStringLiteral("payload: expected %1 bytes of %2 evidence").arg(kPayloadBytes).arg(kAuthType));
    if (static_cast<quint8>(payload.at(0)) != kPayloadVersion)
        return refuse(QStringLiteral("payload: unknown %1 version %2").arg(kAuthType).arg(static_cast<quint8>(payload.at(0))));
    quint64 nonce = 0;
    for (int i = 1; i < kPayloadBytes; ++i)
        nonce = (nonce << 8) | static_cast<quint8>(payload.at(i));

    QString why;
    const QByteArray digest = bindingDigest(domain, authType, action, audience, &why);
    if (digest.isEmpty())
        return refuse(why);
    const int got = leadingZeroBits(work(digest, nonce));
    if (got < bits)
        return refuse(QStringLiteral("proof of work below this allocator's price: %1 of %2 bits").arg(got).arg(bits));

    QJsonObject o;
    o["ok"] = true;
    o["nullifier"] = QString::fromLatin1(action.toHex());
    o["identity"] = req.value(QLatin1String("peer_id")).toString();
    o["scheme"] = QString::fromLatin1(kAuthType);
    if (caps.acceptedActions.contains(action))
        return o;

    const QDateTime hourAgo = now.addSecs(-3600);
    while (!caps.acceptedAt.isEmpty() && caps.acceptedAt.first() <= hourAgo)
        caps.acceptedAt.removeFirst();
    if (caps.acceptedTotal >= total)
        return refuse(QStringLiteral("allocator cap reached: %1 memberships granted").arg(caps.acceptedTotal));
    if (caps.acceptedAt.size() >= perHour)
        return refuse(QStringLiteral("allocator busy: %1 memberships in the last hour; try again later").arg(caps.acceptedAt.size()));
    caps.acceptedAt.append(now);
    ++caps.acceptedTotal;
    caps.acceptedActions.insert(action);
    return o;
}

} // namespace feedbackpow
