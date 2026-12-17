// Unit tests for src/FeedbackLogic.*: the decisions ported from feedback_ui's net.js, rln.js and
// gift.js (their node tests, test/*.test.mjs in feedback-app <= 0.2.8, case by case), and the form
// check. Fixtures are real answers: miner-* from a logosctl node on Testnet v0.4 (delivery_module
// 0.4.0, rln_module 0.20.0) on 2026-12-06; sneg-alloc-* from rln_module 0.20.3 against the Desk
// allocator (membership_allocation_module 0.1.3 + feedback_core 0.2.0) on 2026-12-17.
// Run: tests/run.sh
#include "FeedbackLogic.h"
#include "check.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

using namespace fblogic;

static QString fixture(const char* name)
{
    QFile f(QStringLiteral(FIXTURES "/") + QLatin1String(name));
    if (!f.open(QIODevice::ReadOnly)) {
        std::fprintf(stderr, "missing fixture %s\n", name);
        ++check::failures();
        return {};
    }
    return QString::fromUtf8(f.readAll()).trimmed();
}
static QJsonObject obj(const QString& json) { return QJsonDocument::fromJson(json.toUtf8()).object(); }
static QString js(const QJsonObject& o) { return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)); }

// ENR the probe node returned on cluster 2 (net.test.mjs)
static const QString kEnrC2 = QStringLiteral(
    "enr:-K24QNRtRffo_rnJP_EQG3P5pPKiAkj7RBp5Z2HZy2OK3tgJE7MfdPn-wd3a-4mgCAcUuoNImIguyOcztVb7-aNHmxMPgmlkgnY0im11bHRp"
    "YWRkcnOAgnJzkwACCAAAAAEAAgADAAQABQAGAAeJc2VjcDI1NmsxoQKW6rTiysIQRblYCVu-Kl1HBZRkP1ChgdLskFOqo1RSGIN0Y3CCpgODdWRw"
    "guSChXdha3UyDQ");
static const QString kRelay =
    QStringLiteral("logos:testnet:e72240617cdefc92c4f7ec302bbc0127e74ea426ec5680fcea4ba3058071c834");

// ---- net.js ----

TEST("node config: the plain logos.test preset, RLN left on")
{
    const QJsonObject c = obj(nodeConfig());
    CHECK_EQ(c.value("preset").toString(), "logos.test");
    CHECK_EQ(c.value("mode").toString(), "Core");
    CHECK(c.value("relay").toBool());
    CHECK(!c.contains("entryNodes"));  // the preset carries the redeployed v0.4 fleet
    CHECK(!c.contains("rln-relay"));   // RLN is not switched off
    CHECK(!c.contains("mix"));
    CHECK_EQ(c.value("tcpPort").toInt(), 0);  // OS-assigned ports
}

TEST("refused or failed send, sorted (delivery 0.4)")
{
    // live, 2026-12-06: accepted, then messageError NotPropagated while the membership was provisioning
    CHECK_EQ(refusalKind("NotPropagated: Unable to send within the delivery window"), "rln");
    CHECK_EQ(refusalKind("The node does not have a usable RLN membership"), "rln");
    CHECK_EQ(refusalKind("rate limit exceeded for this epoch"), "rate");
    CHECK_EQ(refusalKind("node is not started"), "notConnected");
    CHECK_EQ(refusalKind("Context not initialized"), "notConnected");
    CHECK_EQ(refusalKind("something odd"), "other");
    CHECK_EQ(refusalKind(""), "other");
    CHECK(errorReachedNetwork("NotStored"));  // propagated, only the store didn't confirm
    CHECK(!errorReachedNetwork("NotPropagated"));
    CHECK(!errorReachedNetwork("0xabc"));
}

TEST("ENR -> cluster")
{
    CHECK_EQ(clusterFromEnr(kEnrC2), 2);
    CHECK_EQ(clusterFromEnr(""), -1);
    CHECK_EQ(clusterFromEnr("enr:not-base64!!"), -1);
    CHECK_EQ(clusterFromEnr("not an enr"), -1);
}

TEST("ENR with the cluster bytes changed to 3 reads as 3")
{
    QString b64 = kEnrC2.mid(4);
    b64.replace('-', '+').replace('_', '/');
    QByteArray b = QByteArray::fromBase64(b64.toLatin1());
    const QByteArray needle("\x72\x73\x93\x00\x02", 5);  // 'rs', the 0x93 string header, cluster 0x0002
    const int i = b.indexOf(needle);
    CHECK(i > 0);
    b[i + 4] = 3;
    QString enr3 = QString::fromLatin1(b.toBase64());
    enr3.replace('+', '-').replace('/', '_');
    while (enr3.endsWith('=')) enr3.chop(1);
    CHECK_EQ(clusterFromEnr("enr:" + enr3), 3);
}

TEST("createNode refusal = another app owns the node")
{
    CHECK(isAlreadyInitialized("Context already initialized"));
    CHECK(!isAlreadyInitialized("service discovery setup failed"));
    CHECK(!isAlreadyInitialized(""));
}

TEST("rlnState name, as an object or JSON text")
{
    CHECK_EQ(rlnStateName(QVariantMap{{"message", ""}, {"state", "Disabled"}}), "Disabled");
    CHECK_EQ(rlnStateName(QStringLiteral(R"({"state":"Failed","message":"rln module start failed"})")), "Failed");
    CHECK_EQ(rlnStateName(QVariant()), "");
    CHECK_EQ(rlnStateName(QStringLiteral("not json")), "");
}

TEST("connection status: Connected and PartiallyConnected count, Disconnected does not")
{
    CHECK(isConnected("Connected"));
    CHECK(isConnected("PartiallyConnected"));
    CHECK(!isConnected("Disconnected"));
    CHECK(!isConnected(""));
}

TEST("classify: checking until the cluster is read, then the honest state")
{
    // delivery 0.4: every logos.test node runs RLN and gets its membership by itself: RLN on is normal
    CHECK_EQ(classify({2, false}), "ok");
    CHECK_EQ(classify({3, false}), "wrongNetwork");
    CHECK_EQ(classify({-1, false}), "checking");
    // delivery stopped answering (crashed after a second start(), 2026-11-12)
    CHECK_EQ(classify({-1, true}), "unreachable");
    CHECK_EQ(classify({2, true}), "unreachable");
}

TEST("send gating: only a verified ok lets a send through")
{
    CHECK(canSend("ok"));
    for (const char* s : {"checking", "wrongNetwork", "unreachable", "", "sideways"}) CHECK(!canSend(s));
}

TEST("restart loop (#6): advised on one node, blocked again on another")
{
    const QString a = QStringLiteral("16Uiu2HAm5wEUCLQ1n8f2RWnQfpmhoGMShMpPGTiyaH4M8etMc63D");  // run 1
    const QString b = QStringLiteral("16Uiu2HAmKs9qVZFmecvwNSDsRAbRRzUMHuNiFPpABZ7NKPcV7ZXX");  // run 2
    CHECK(!isLoop("", a));  // first time: advise
    CHECK(!isLoop(a, a));   // reopened Feedback, same Basecamp run: keep advising
    CHECK(isLoop(a, b));    // restarted and still blocked
    CHECK(!isLoop(a, ""));
}

// ---- rln.js ----

TEST("rlnState: the Messaging registry comes from the node")
{
    const QJsonObject ready = stateObject(fixture("miner-rlnState.json"));
    const Scope s = scope(ready);
    CHECK_EQ(s.registryId, kRelay);
    CHECK_EQ(s.rlnIdentifier, "5e269b6a19fce081f5808b13442dcbc3522197638dd38df5a28bc4e55236b977");
    CHECK_EQ(statusBeforeQuery(ready, true), "");  // ask
    CHECK(stateObject(QVariant(ready.toVariantMap())) == ready);
    CHECK(stateObject(QStringLiteral("not json")).isEmpty());
    CHECK(stateObject(QVariant()).isEmpty());
}

TEST("rlnState not Ready: never guess")
{
    const QJsonObject ready = stateObject(fixture("miner-rlnState.json"));
    CHECK_EQ(statusBeforeQuery(ready, false), kUnknown);  // no node: stale state doesn't count
    CHECK_EQ(statusBeforeQuery(obj(R"({"state":"Initializing"})"), true), kUnknown);
    CHECK_EQ(statusBeforeQuery(obj(R"({"state":"Failed","message":"x"})"), true), kUnknown);
    CHECK_EQ(statusBeforeQuery(obj(R"({"state":"Sideways"})"), true), kUnknown);
    CHECK_EQ(statusBeforeQuery(obj(R"({"state":"Disabled"})"), true), kOff);
    CHECK_EQ(statusBeforeQuery(obj(R"({"state":"Ready"})"), true), kUnknown);  // names no registry
}

TEST("membership: active, not active, unknown")
{
    CHECK_EQ(statusFromMembership(fixture("miner-messaging-active.json")), kActive);
    for (const char* s : {"pending", "failed", "expired", "erased", "unknown"})
        CHECK_EQ(statusFromMembership(QStringLiteral(R"({"state":"%1"})").arg(QLatin1String(s))), kNotActive);
    CHECK_EQ(statusFromMembership(R"({"state":"unknown","provisioning":{"step":"delegating"}})"), kNotActive);
    CHECK_EQ(statusFromMembership(R"({"state":"unknown","provisioning":{"step":"awaiting_funding"}})"), kNotActive);
    for (const char* a : {"", "not json", "[1,2]", R"({"state":"sideways"})", R"({"error":{"class":"not_ready","kind":"locked"}})"})
        CHECK_EQ(statusFromMembership(QLatin1String(a)), kUnknown);
}

// ---- gift.js ----

TEST("ask the Desk only when there is no live membership and nothing in flight")
{
    CHECK(!canAsk(fixture("miner-messaging-active.json")));
    CHECK(canAsk(fixture("sneg-alloc-refused-bad-pow.json")));  // failed: ask again
    CHECK(canAsk(R"({"registry_id":"r","state":"unknown"})"));
    CHECK(canAsk(R"({"state":"expired"})"));
    CHECK(!canAsk(R"({"state":"pending"})"));
    CHECK(!canAsk(R"({"state":"grace_period"})"));
    for (const char* step : {"delegating", "waiting_for_wallet", "registering"})
        CHECK(!canAsk(QStringLiteral(R"({"state":"unknown","provisioning":{"step":"%1"}})").arg(QLatin1String(step))));
    CHECK(canAsk(R"({"state":"unknown","provisioning":{"step":"awaiting_funding"}})"));
}

TEST("never guess: unreadable answers and in-band errors do not ask")
{
    for (const char* a : {"", "not json", "\"active\"", R"({"error":{"kind":"internal","message":"x"}})", R"({"state":"something-new"})"})
        CHECK(!canAsk(QLatin1String(a)));
}

TEST("register options: the pinned allocator, delegated, discovery off, the Desk price")
{
    const QJsonArray opts = QJsonDocument::fromJson(registerOptions().toUtf8()).array();
    QJsonObject m;
    QSet<QString> keys;
    for (const auto& v : opts) {
        const QJsonObject o = v.toObject();
        CHECK(o.value("value").isString());  // RegistryOptions: strings only
        keys.insert(o.value("key").toString());
        m.insert(o.value("key").toString(), o.value("value"));
    }
    const Allocator& a = deskAllocator();
    CHECK_EQ(m.value("delegated").toString(), "true");
    CHECK_EQ(m.value("discover").toString(), "false");
    CHECK_EQ(m.value("allocator_peer_id").toString(), a.peerId);
    CHECK_EQ(a.peerId, "16Uiu2HAm8joneAQcg39oXopPvNpNPDdYdcWTu3YUdmqHKWBMa8xi");
    CHECK_EQ(m.value("allocator_multiaddr").toString(), "/dns4/sneg-logos.duckdns.org/tcp/9101");
    CHECK_EQ(m.value("auth_type").toString(), "feedback-pow");
    CHECK_EQ(m.value("auth_provider").toString(), "feedback_core");
    CHECK_EQ(m.value("rate_limit").toString(), "100");
    const QJsonObject args = obj(m.value("auth_args").toString());
    CHECK_EQ(args.value("bits").toInt(), 20);
    CHECK_EQ(args.value("audience").toString(), a.peerId);
    CHECK(!m.contains("auth_payload"));
    CHECK_EQ(keys.size(), opts.size());  // duplicate keys are invalid_argument
}

TEST("outcome: the allocator and module words are passed on, not invented")
{
    Outcome o = outcome(fixture("sneg-alloc-refused-bad-pow.json"));
    CHECK_EQ(o.state, "failed");
    CHECK_EQ(o.reason, "proof of work below this allocator's price: 0 of 20 bits");
    o = outcome(fixture("sneg-alloc-gate-passed-unfunded.json"));
    CHECK_EQ(o.state, "failed");
    CHECK(o.reason.startsWith("register_member refused: insufficient_balance"));
    o = outcome(fixture("miner-messaging-active.json"));
    CHECK_EQ(o.state, "active");
    CHECK_EQ(o.reason, "");
    CHECK_EQ(outcome(R"({"state":"pending"})").state, "pending");
    o = outcome(R"({"error":{"kind":"invalid_argument","message":"bad"}})");
    CHECK_EQ(o.state, "failed");
    CHECK_EQ(o.reason, "bad");
    CHECK_EQ(outcome("junk").state, "unknown");
}

// ---- the form (new: the check the Desk applies, now before sealing) ----

TEST("form: a quick report and a questionnaire pass, as the view sends them")
{
    QString err;
    QJsonObject p = checkForm(R"({"kind":"quick","title":"Tabs","topic":"home","message":"Hi","public_share":false,"build":"0.3.0"})", &err);
    CHECK_EQ(err, "");
    CHECK_EQ(p.value("title").toString(), "Tabs");
    CHECK_EQ(topicFor(p), kQuickTopic);
    p = checkForm(R"({"kind":"questionnaire","answers":{"q1":4,"q2":"a","q3":"","q4":"b"},"public_share":true})", &err);
    CHECK_EQ(err, "");
    CHECK_EQ(topicFor(p), kQuestionnaireTopic);
    CHECK_EQ(p.value("answers").toObject().value("q1").toInt(), 4);
}

TEST("form refused: malformed input never reaches the seal")
{
    struct Case { const char* form; const char* error; };
    const Case cases[] = {
        {"not json", "not_json"},
        {"[1]", "not_object"},
        {R"({"kind":"bug","title":"x"})", "bad_kind"},
        {R"({"kind":"quick"})", "empty"},
        {R"({"kind":"quick","title":"","message":""})", "empty"},
        {R"({"kind":"quick","title":"x","contact":"me@x"})", "unknown_field:contact"},
        {R"({"kind":"quick","title":"x","hostname":"box"})", "unknown_field:hostname"},
        {R"({"kind":"quick","title":"x","topic":"elsewhere"})", "unknown_topic"},
        {R"({"kind":"quick","title":1})", "bad_type:title"},
        {R"({"kind":"quick","title":"x","public_share":"yes"})", "bad_type:public_share"},
        {R"({"kind":"questionnaire","answers":{"q1":0}})", "bad_rating"},
        {R"({"kind":"questionnaire","answers":{"q1":6}})", "bad_rating"},
        {R"({"kind":"questionnaire","answers":{"q2":"no rating"}})", "bad_rating"},
        {R"({"kind":"questionnaire","answers":"x"})", "bad_type:answers"},
        {R"({"kind":"questionnaire","answers":{"q1":3,"q2":7}})", "bad_type:answers.q2"},
    };
    for (const Case& c : cases) {
        QString err;
        const QJsonObject p = checkForm(QLatin1String(c.form), &err);
        CHECK(p.isEmpty());
        CHECK_EQ(err, QLatin1String(c.error));
    }
}

TEST("form refused: the Desk's length limits, checked before sending")
{
    QString err;
    checkForm(js({{"kind", "quick"}, {"title", QString(kTitleMax + 1, 'x')}}), &err);
    CHECK_EQ(err, "too_long:title");
    checkForm(js({{"kind", "quick"}, {"message", QString(kMessageMax + 1, 'x')}}), &err);
    CHECK_EQ(err, "too_long:message");
    checkForm(js({{"kind", "quick"}, {"title", "x"}, {"build", QString(kBuildMax + 1, 'x')}}), &err);
    CHECK_EQ(err, "too_long:build");
    QJsonObject answers{{"q1", 3}, {"q2", QString(kAnswerMax + 1, 'x')}};
    checkForm(js({{"kind", "questionnaire"}, {"answers", answers}}), &err);
    CHECK_EQ(err, "too_long:answers.q2");
    QJsonObject many{{"q1", 3}};
    for (int i = 2; i <= kMaxAnswers + 1; ++i) many.insert(QStringLiteral("q%1").arg(i), "x");
    checkForm(js({{"kind", "questionnaire"}, {"answers", many}}), &err);
    CHECK_EQ(err, "too_many_answers");
    // at the limit is fine
    const QJsonObject ok = checkForm(js({{"kind", "quick"}, {"title", QString(kTitleMax, 'x')},
                                          {"message", QString(kMessageMax, 'x')}}), &err);
    CHECK(!ok.isEmpty());
    CHECK_EQ(err, "");
}

TEST("reference code: FB- and four unambiguous characters")
{
    const QString r = referenceCode(0, 1, 30, 31);
    CHECK_EQ(r, "FB-AB89");
    CHECK_EQ(referenceCode(32, 33, 64, 65), "FB-ABAB");  // wraps the 32-letter alphabet
    for (quint32 i = 0; i < 64; ++i) {
        const QString c = referenceCode(i, i * 7, i * 13, i * 31);
        for (QChar ch : c.mid(3)) CHECK(!QStringLiteral("01IO").contains(ch));
    }
}

int main() { return check::runAll(); }
