// Unit test for the feedback-pow auth vector: produce -> verify round trip, and every refusal.
// Build: see core/test/run.sh (Qt Core only).
#include "../FeedbackPow.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <cstdio>

using namespace feedbackpow;

static int failures = 0;
#define CHECK(cond, what)                                                                                     \
    do {                                                                                                      \
        if (!(cond)) {                                                                                        \
            ++failures;                                                                                       \
            std::fprintf(stderr, "FAIL %s (line %d)\n", what, __LINE__);                                      \
        } else {                                                                                              \
            std::printf("ok   %s\n", what);                                                                   \
        }                                                                                                     \
    } while (0)

static QString js(const QJsonObject& o) { return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)); }

static const QString kAction = QStringLiteral("0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20");

static QJsonObject verifyReq(const QString& payload, const QJsonObject& cfg, const QString& action = kAction)
{
    QJsonObject r;
    r["auth_type"] = kAuthType;
    r["payload_hex"] = payload;
    r["domain"] = "rln-membership";
    r["action_hex"] = action;
    r["config"] = cfg;
    r["peer_id"] = "16Uiu2HAmTest";
    return r;
}

static QString produceFor(int bits, const QString& audience, const QString& action = kAction)
{
    QJsonObject args;
    args["bits"] = bits;
    args["audience"] = audience;
    QJsonObject r;
    r["auth_type"] = kAuthType;
    r["domain"] = "rln-membership";
    r["action_hex"] = action;
    r["args"] = QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact));  // a string, as rln_module forwards auth_args
    return produce(js(r)).value("payload_hex").toString();
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QJsonObject cfg;
    cfg["bits"] = 16;
    cfg["audience"] = "desk";
    cfg["perHour"] = 2;
    cfg["total"] = 3;

    // Known answer for the binding digest, from docs/auth-vectors.md 4.1 (lez-allowlist, empty audience):
    // the same construction must give the same bytes.
    QString why;
    const QByteArray kaction = QByteArray::fromHex(kAction.toLatin1());
    CHECK(QString::fromLatin1(bindingDigest("rln-membership", "lez-allowlist", kaction, "", &why).toHex())
              == "d1f956730b8338a3d79c3ab19a9b3454b5b3d9b4ba2b78c605f1faf349b023a8",
          "binding digest matches the auth-vectors known answer");

    Caps caps;
    const QString p16 = produceFor(16, "desk");
    CHECK(p16.size() == 18 && p16.startsWith("01"), "produce gives a 9-byte v1 payload");
    QJsonObject v = verify(js(verifyReq(p16, cfg)), caps);
    CHECK(v.value("ok").toBool() && v.value("nullifier").toString() == kAction, "valid work accepted, nullifier = action");
    CHECK(caps.acceptedTotal == 1, "accept counted");

    v = verify(js(verifyReq(p16, cfg)), caps);
    CHECK(v.value("ok").toBool() && caps.acceptedTotal == 1, "replay of an accepted action passes uncounted (nullifier store decides)");

    // Refusals: the requester's input.
    v = verify(js(verifyReq(produceFor(16, "other-desk"), cfg)), caps);
    CHECK(!v.value("ok").toBool() && v.contains("reason"), "work for another audience refused");
    v = verify(js(verifyReq("", cfg)), caps);
    CHECK(!v.value("ok").toBool() && v.contains("reason"), "empty payload refused");
    v = verify(js(verifyReq("02" + p16.mid(2), cfg)), caps);
    CHECK(!v.value("ok").toBool() && v.value("reason").toString().contains("version"), "unknown payload version refused");
    v = verify(js(verifyReq(p16 + "00", cfg)), caps);
    CHECK(!v.value("ok").toBool(), "trailing bytes refused");
    v = verify(js(verifyReq("zz" + p16.mid(2), cfg)), caps);
    CHECK(!v.value("ok").toBool(), "non-hex payload refused");
    const QString other = QStringLiteral("ff") + kAction.mid(2);
    v = verify(js(verifyReq(p16, cfg, other)), caps);
    CHECK(!v.value("ok").toBool() && v.value("reason").toString().contains("bits"), "work for another action refused");
    QJsonObject dear = cfg;
    dear["bits"] = 30;
    v = verify(js(verifyReq(produceFor(16, "desk", other), dear)), caps);
    CHECK(!v.value("ok").toBool() && v.value("reason").toString().contains("of 30 bits"), "work below the allocator's price refused");
    v = verify(js(verifyReq(p16, cfg, "abc")), caps);
    CHECK(!v.value("ok").toBool(), "bad action hex refused");

    // Errors: operator config and malformed requests fail closed.
    QJsonObject noBits = cfg;
    noBits.remove("bits");
    CHECK(verify(js(verifyReq(p16, noBits)), caps).contains("error"), "config without bits is an error");
    QJsonObject cheap = cfg;
    cheap["bits"] = 4;
    CHECK(verify(js(verifyReq(p16, cheap)), caps).contains("error"), "config.bits below the floor is an error");
    QJsonObject r = verifyReq(p16, cfg);
    r.remove("config");
    CHECK(verify(js(r), caps).contains("error"), "missing config is an error");
    r = verifyReq(p16, cfg);
    r["auth_type"] = "peer-any";
    CHECK(verify(js(r), caps).contains("error"), "another auth_type is an error");
    CHECK(verify(QStringLiteral("not json"), caps).contains("error"), "malformed request is an error");
    r = verifyReq(p16, cfg);
    r["domain"] = "Bad/Domain";
    CHECK(verify(js(r), caps).contains("error"), "bad domain is an error");

    // Caps: perHour 2, total 3.
    const QString a2 = QStringLiteral("02") + kAction.mid(2);
    const QString a3 = QStringLiteral("03") + kAction.mid(2);
    const QString a4 = QStringLiteral("04") + kAction.mid(2);
    const QDateTime t0 = QDateTime::currentDateTimeUtc();
    Caps c2;
    CHECK(verify(js(verifyReq(produceFor(16, "desk", a2), cfg, a2)), c2, t0).value("ok").toBool(), "cap: first in the hour");
    CHECK(verify(js(verifyReq(produceFor(16, "desk", a3), cfg, a3)), c2, t0).value("ok").toBool(), "cap: second in the hour");
    v = verify(js(verifyReq(produceFor(16, "desk", a4), cfg, a4)), c2, t0);
    CHECK(!v.value("ok").toBool() && v.value("reason").toString().contains("busy"), "cap: third in the hour refused");
    CHECK(verify(js(verifyReq(produceFor(16, "desk", a4), cfg, a4)), c2, t0.addSecs(3601)).value("ok").toBool(), "cap: an hour later accepted");
    const QString a5 = QStringLiteral("05") + kAction.mid(2);
    v = verify(js(verifyReq(produceFor(16, "desk", a5), cfg, a5)), c2, t0.addSecs(7300));
    CHECK(!v.value("ok").toBool() && v.value("reason").toString().contains("cap reached"), "cap: total reached refused");

    // Producer errors.
    QJsonObject pr;
    pr["auth_type"] = "peer-any";
    pr["domain"] = "rln-membership";
    pr["action_hex"] = kAction;
    CHECK(produce(js(pr)).contains("error"), "produce: other auth_type is an error");
    pr["auth_type"] = kAuthType;
    pr["action_hex"] = "00";
    CHECK(produce(js(pr)).contains("error"), "produce: bad action is an error");
    pr["action_hex"] = kAction;
    pr["args"] = QJsonObject{{"bits", 99}};
    CHECK(produce(js(pr)).contains("error"), "produce: bits out of range is an error");

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
