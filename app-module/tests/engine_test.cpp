// Unit tests for src/FeedbackEngine.*: what feedback_core does behind the Feedback app's screen,
// driven through fake delivery_module / rln_module ports and a fake clock. The refusal paths
// first: a send while not connected, no RLN membership, the allocator refusing, a malformed form,
// a node on another network, a node that stops answering; nothing counts as sent before delivery
// confirms it. Run: tests/run.sh
#include "FeedbackEngine.h"
#include "check.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>

using namespace fbengine;

// The caller feedback_core sees when feedback_ui's backend calls it, and others.
static fblogic::Caller app() { return {"module", "feedback_ui_backend"}; }
static fblogic::Caller module(const char* name) { return {"module", name}; }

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

static const QString kEnrC2 = QStringLiteral(
    "enr:-K24QNRtRffo_rnJP_EQG3P5pPKiAkj7RBp5Z2HZy2OK3tgJE7MfdPn-wd3a-4mgCAcUuoNImIguyOcztVb7-aNHmxMPgmlkgnY0im11bHRp"
    "YWRkcnOAgnJzkwACCAAAAAEAAgADAAQABQAGAAeJc2VjcDI1NmsxoQKW6rTiysIQRblYCVu-Kl1HBZRkP1ChgdLskFOqo1RSGIN0Y3CCpgODdWRw"
    "guSChXdha3UyDQ");

static QString enrWithCluster(int cluster)
{
    QString b64 = kEnrC2.mid(4);
    b64.replace('-', '+').replace('_', '/');
    QByteArray b = QByteArray::fromBase64(b64.toLatin1());
    b[b.indexOf(QByteArray("\x72\x73\x93\x00\x02", 5)) + 4] = static_cast<char>(cluster);
    QString e = QString::fromLatin1(b.toBase64());
    e.replace('+', '-').replace('/', '_');
    while (e.endsWith('=')) e.chop(1);
    return "enr:" + e;
}

static Answer ok(const QVariant& v = QVariant(true)) { return {true, v, {}}; }
static Answer err(const QString& e) { return {false, {}, e}; }

// Every call is recorded and answered by the test, in order, so nothing happens by itself.
class FakePorts : public Ports {
public:
    struct Call {
        QString method;
        QStringList args;
        QByteArray payload;
        Reply reply;
    };
    QList<Call> calls;
    QString state;  // the persisted state file
    qint64 now = 1000000;
    quint32 rnd = 0;
    bool sealFails = false;
    int seals = 0;

    void createNode(const QString& c, Reply r) override { calls.append({"createNode", {c}, {}, r}); }
    void start(Reply r) override { calls.append({"start", {}, {}, r}); }
    void connectionStatus(Reply r) override { calls.append({"getConnectionStatus", {}, {}, r}); }
    void rlnState(Reply r) override { calls.append({"rlnState", {}, {}, r}); }
    void nodeInfo(const QString& id, Reply r) override { calls.append({"getNodeInfo", {id}, {}, r}); }
    void send(const QString& t, const QByteArray& p, Reply r) override { calls.append({"send", {t}, p, r}); }
    void membershipState(const QString& reg, const QString& id, Reply r) override
    {
        calls.append({"get_membership_state", {reg, id}, {}, r});
    }
    void registerMembership(const QString& reg, const QString& id, const QString& o, Reply r) override
    {
        calls.append({"register_membership", {reg, id, o}, {}, r});
    }
    QByteArray seal(const QByteArray& plaintext, QString* error) override
    {
        ++seals;
        if (sealFails) {
            *error = QStringLiteral("seal failed");
            return {};
        }
        return "SEALED:" + plaintext;  // stands in for crypto_box_seal
    }
    QString loadState() override { return state; }
    void saveState(const QString& json) override { state = json; }
    qint64 nowMs() override { return now; }
    quint32 random() override { return rnd++; }

    int count(const QString& m) const
    {
        int n = 0;
        for (const Call& c : calls) n += c.method == m;
        return n;
    }
    // Answers the oldest open call of that method; false when there is none.
    bool answer(const QString& m, const Answer& a)
    {
        for (int i = 0; i < calls.size(); ++i) {
            if (calls[i].method == m && calls[i].reply) {
                Reply r = calls[i].reply;
                calls[i].reply = nullptr;
                r(a);
                return true;
            }
        }
        return false;
    }
    void answerAll(const QString& m, const Answer& a) { while (answer(m, a)) {} }
    QString arg(const QString& m, int i) const
    {
        const Call* c = last(m);
        return c ? c->args.value(i) : QString();
    }
    const Call* last(const QString& m) const
    {
        for (int i = calls.size() - 1; i >= 0; --i)
            if (calls[i].method == m) return &calls[i];
        return nullptr;
    }
};

struct Harness {
    FakePorts ports;
    Engine engine{ports};
    QStringList sent, failed;
    QJsonObject lastStatus;
    int statusEvents = 0;

    Harness()
    {
        engine.onSent = [this](const QString& id) { sent << id; };
        engine.onFailed = [this](const QString& id, const QString& why) { failed << id + "|" + why; };
        engine.onStatusChanged = [this](const QJsonObject& s) { lastStatus = s; ++statusEvents; };
    }
    // One delivery poll, answered: connection status, rlnState, then the node facts it asks for.
    void poll(const QString& connection, const QString& enr = kEnrC2, const QString& rlnState = {})
    {
        engine.pollDelivery();
        ports.answer("getConnectionStatus", ok(connection));
        ports.answer("rlnState", ok(rlnState.isEmpty() ? fixture("miner-rlnState.json") : rlnState));
        ports.answer("getNodeInfo", ok(enr));    // ENR
        ports.answer("getNodeInfo", ok(QStringLiteral("16Uiu2HAmPeerA")));  // PeerId (adopted only)
    }
    // Our own node, connected on cluster 2.
    void connected()
    {
        engine.startUp();
        ports.answer("createNode", ok());
        ports.answer("start", ok());
        poll("Connected");
    }
    QJsonObject submitQuick(const QString& title = "[test] title")
    {
        return engine.submit(QStringLiteral(R"({"kind":"quick","title":"%1","topic":"home","message":"m"})").arg(title));
    }
    QJsonObject st() const { return engine.status(); }
    QString outbox(const QString& id) const { return st().value("outbox").toObject().value(id).toString(); }
};

// ---- the node ----

TEST("start-up: our own node with the logos.test preset, then start()")
{
    Harness h;
    h.engine.startUp();
    CHECK_EQ(h.ports.count("createNode"), 1);
    CHECK(h.ports.arg("createNode", 0).contains("\"preset\":\"logos.test\""));
    h.ports.answer("createNode", ok());
    CHECK_EQ(h.ports.count("start"), 1);
}

TEST("start-up: a node another app created is adopted and never started again")
{
    Harness h;
    h.engine.startUp();
    h.ports.answer("createNode", err("Context already initialized"));
    CHECK_EQ(h.ports.count("start"), 0);
    h.poll("Connected");
    CHECK_EQ(h.st().value("network").toString(), "ok");
}

TEST("status before anything is known: checking, nothing can be sent, RLN unknown")
{
    Harness h;
    h.engine.startUp();
    const QJsonObject s = h.st();
    CHECK_EQ(s.value("network").toString(), "checking");
    CHECK(!s.value("can_send").toBool());
    CHECK(!s.value("node_ready").toBool());
    CHECK_EQ(s.value("rln").toString(), "unknown");
    CHECK_EQ(s.value("connection").toString(), "unknown");
}

TEST("a node on another network: wrongNetwork, nothing is sent, the response waits")
{
    Harness h;
    h.engine.startUp();
    h.ports.answer("createNode", err("Context already initialized"));
    h.poll("Connected", enrWithCluster(3));
    CHECK_EQ(h.st().value("network").toString(), "wrongNetwork");
    CHECK(!h.st().value("can_send").toBool());
    const QJsonObject r = h.submitQuick();
    CHECK(r.value("ok").toBool());
    CHECK_EQ(r.value("state").toString(), "queued");
    h.engine.housekeeping();
    CHECK_EQ(h.ports.count("send"), 0);
    CHECK_EQ(h.st().value("queued").toInt(), 1);
}

TEST("delivery stops answering: unreachable after 30 s, nothing is sent")
{
    Harness h;
    h.connected();
    h.ports.now += Engine::kNoAnswerMs + 1;
    h.engine.pollDelivery();
    h.ports.answer("getConnectionStatus", err("Module not connected"));
    h.ports.answer("rlnState", err("Module not connected"));
    CHECK_EQ(h.st().value("network").toString(), "unreachable");
    CHECK(!h.st().value("can_send").toBool());
}

TEST("restart loop (#6): blocked again on a different node after the advised restart")
{
    QString saved;
    {
        Harness h;
        h.engine.startUp();
        h.ports.answer("createNode", err("Context already initialized"));
        h.poll("Connected", enrWithCluster(3));
        CHECK_EQ(h.st().value("network").toString(), "wrongNetwork");
        CHECK(!h.st().value("after_restart").toBool());
        saved = h.ports.state;
    }
    Harness h2;  // Basecamp restarted: a fresh node, another peer id
    h2.ports.state = saved;
    h2.engine.startUp();
    h2.ports.answer("createNode", err("Context already initialized"));
    h2.engine.pollDelivery();
    h2.ports.answer("getConnectionStatus", ok("Connected"));
    h2.ports.answer("rlnState", ok(fixture("miner-rlnState.json")));
    h2.ports.answer("getNodeInfo", ok(enrWithCluster(3)));
    h2.ports.answer("getNodeInfo", ok(QStringLiteral("16Uiu2HAmPeerB")));
    CHECK(h2.st().value("after_restart").toBool());
}

// ---- sending ----

TEST("happy path: sealed, sent on the quick topic, sent only once delivery confirms it")
{
    Harness h;
    h.connected();
    CHECK(h.st().value("can_send").toBool());
    const QJsonObject r = h.submitQuick();
    CHECK(r.value("ok").toBool());
    const QString id = r.value("id").toString();
    CHECK(!id.isEmpty());
    CHECK(r.value("ref").toString().startsWith("FB-"));
    CHECK_EQ(r.value("state").toString(), "sending");
    const FakePorts::Call* s = h.ports.last("send");
    CHECK(s != nullptr);
    if (!s) return;
    CHECK_EQ(s->args.value(0), "/logos-feedback/1/quick/json");
    // the wire: base64 text of the sealed payload, as feedback_ui 0.2.x sent it
    const QByteArray sealed = QByteArray::fromBase64(s->payload);
    CHECK(sealed.startsWith("SEALED:"));
    const QJsonObject p = QJsonDocument::fromJson(sealed.mid(7)).object();
    CHECK_EQ(p.value("kind").toString(), "quick");
    CHECK_EQ(p.value("v").toInt(), 1);
    CHECK_EQ(p.value("ref").toString(), r.value("ref").toString());
    CHECK(p.value("ts").toDouble() > 0);
    h.ports.answer("send", ok("0xhash1"));
    CHECK_EQ(h.outbox(id), "sending");  // accepted is not sent (G2)
    CHECK(h.sent.isEmpty());
    h.engine.messageConfirmed("0xhash1");
    CHECK_EQ(h.outbox(id), "sent");
    CHECK_EQ(h.sent.value(0), id);
    CHECK_EQ(h.st().value("queued").toInt(), 0);
}

TEST("questionnaire goes on its own topic")
{
    Harness h;
    h.connected();
    h.engine.submit(R"({"kind":"questionnaire","answers":{"q1":5,"q2":"x","q3":"","q4":""}})");
    CHECK_EQ(h.ports.arg("send", 0), "/logos-feedback/1/questionnaire/json");
}

TEST("refused: send while not connected waits in the queue, then goes once connected")
{
    Harness h;
    h.engine.startUp();
    h.ports.answer("createNode", ok());
    h.ports.answer("start", ok());
    h.poll("Disconnected");
    CHECK(!h.st().value("can_send").toBool());
    const QJsonObject r = h.submitQuick();
    CHECK(r.value("ok").toBool());
    CHECK_EQ(r.value("state").toString(), "queued");
    CHECK_EQ(h.ports.count("send"), 0);
    CHECK_EQ(h.st().value("queued").toInt(), 1);
    CHECK(h.ports.state.contains(r.value("id").toString()));  // persisted
    h.poll("Connected");
    h.engine.housekeeping();
    CHECK_EQ(h.ports.count("send"), 1);
    CHECK_EQ(h.outbox(r.value("id").toString()), "sending");
}

TEST("refused: no RLN membership, delivery refuses the send; it waits and says why")
{
    Harness h;
    h.connected();
    const QString id = h.submitQuick().value("id").toString();
    h.ports.answer("send", err("The node does not have a usable RLN membership"));
    CHECK_EQ(h.outbox(id), "queued");
    CHECK_EQ(h.failed.value(0).section('|', 0, 0), id);
    const QJsonObject refusal = h.st().value("refusal").toObject();
    CHECK_EQ(refusal.value("kind").toString(), "rln");
    CHECK_EQ(h.st().value("queued").toInt(), 1);
    CHECK(h.ports.state.contains(id));
    // retried on the next round, not before
    h.engine.housekeeping();
    CHECK_EQ(h.ports.count("send"), 2);
    h.ports.answer("send", ok("0xh2"));
    h.engine.messageConfirmed("0xh2");
    CHECK_EQ(h.outbox(id), "sent");
    CHECK(!h.ports.state.contains(id));  // gone from the persisted queue
}

TEST("refused: an accepted send that fails (NotPropagated) goes back to the queue")
{
    Harness h;
    h.connected();
    const QString id = h.submitQuick().value("id").toString();
    h.ports.answer("send", ok("0xh"));
    h.engine.messageError("0xh", "NotPropagated", "Unable to send within the delivery window");
    CHECK_EQ(h.outbox(id), "queued");
    CHECK(h.sent.isEmpty());
    CHECK_EQ(h.st().value("refusal").toObject().value("kind").toString(), "rln");
}

TEST("NotStored counts as sent: it reached the network, a resend would arrive twice")
{
    Harness h;
    h.connected();
    const QString id = h.submitQuick().value("id").toString();
    h.ports.answer("send", ok("0xh"));
    h.engine.messageError("0xh", "NotStored", "no store node");
    CHECK_EQ(h.outbox(id), "sent");
}

TEST("no confirmation in 60 s: unconfirmed, never resent; a late confirmation still counts")
{
    Harness h;
    h.connected();
    const QString id = h.submitQuick().value("id").toString();
    h.ports.answer("send", ok("0xh"));
    h.ports.now += Engine::kConfirmTimeoutMs + 1;
    h.engine.housekeeping();
    CHECK_EQ(h.outbox(id), "unconfirmed");
    CHECK_EQ(h.st().value("unconfirmed").toInt(), 1);
    h.engine.housekeeping();
    CHECK_EQ(h.ports.count("send"), 1);  // never resent
    h.engine.messageConfirmed("0xh");
    CHECK_EQ(h.outbox(id), "sent");
    CHECK_EQ(h.st().value("unconfirmed").toInt(), 0);
}

TEST("a confirmation for a message we never sent changes nothing")
{
    Harness h;
    h.connected();
    const QString id = h.submitQuick().value("id").toString();
    h.ports.answer("send", ok("0xmine"));
    h.engine.messageConfirmed("0xsomeone-else");
    h.engine.messageError("0xsomeone-else", "NotPropagated", "x");
    CHECK_EQ(h.outbox(id), "sending");
    CHECK(h.sent.isEmpty());
    CHECK(h.failed.isEmpty());
}

TEST("refused: a malformed form is answered with the reason; nothing is sealed, sent or queued")
{
    Harness h;
    h.connected();
    for (const char* form : {"not json", R"({"kind":"quick"})", R"({"kind":"quick","title":"x","contact":"me"})",
                             R"({"kind":"questionnaire","answers":{"q1":9}})"}) {
        const QJsonObject r = h.engine.submit(QLatin1String(form));
        CHECK(!r.value("ok").toBool());
        CHECK(!r.value("error").toString().isEmpty());
        CHECK(!r.contains("id"));
    }
    CHECK_EQ(h.ports.seals, 0);
    CHECK_EQ(h.ports.count("send"), 0);
    CHECK_EQ(h.st().value("queued").toInt(), 0);
}

TEST("refused: a seal failure is reported, nothing is sent or queued")
{
    Harness h;
    h.connected();
    h.ports.sealFails = true;
    const QJsonObject r = h.submitQuick();
    CHECK(!r.value("ok").toBool());
    CHECK_EQ(r.value("error").toString(), "seal_failed");
    CHECK_EQ(h.ports.count("send"), 0);
    CHECK_EQ(h.st().value("queued").toInt(), 0);
}

TEST("the queue survives a restart and is sent from the new session")
{
    QString saved;
    QString id;
    {
        Harness h;
        h.engine.startUp();
        h.ports.answer("createNode", ok());
        h.ports.answer("start", ok());
        id = h.submitQuick().value("id").toString();
        saved = h.ports.state;
    }
    CHECK(saved.contains(id));
    Harness h2;
    h2.ports.state = saved;
    h2.connected();
    CHECK_EQ(h2.st().value("queued").toInt(), 1);
    h2.engine.housekeeping();
    CHECK_EQ(h2.ports.count("send"), 1);
    CHECK_EQ(h2.outbox(id), "sending");
}

TEST("a persisted queue that is not ours or not readable is ignored, never sent")
{
    Harness h;
    h.ports.state = QStringLiteral(R"({"queue":[{"id":"x","topic":"/elsewhere/1/x/json","sealed":"QUJD"},"junk"]})");
    h.connected();
    h.engine.housekeeping();
    CHECK_EQ(h.ports.count("send"), 0);
    CHECK_EQ(h.st().value("queued").toInt(), 0);
}

// ---- RLN and the Feedback Desk ----

static void rlnRead(Harness& h, const QString& answer)
{
    h.engine.pollRln();
    h.ports.answer("get_membership_state", ok(answer));
}

TEST("RLN active: read from the node's own registry, nothing offered")
{
    Harness h;
    h.connected();
    h.engine.pollRln();
    const FakePorts::Call* c = h.ports.last("get_membership_state");
    CHECK(c != nullptr);
    if (!c) return;
    CHECK_EQ(c->args.value(0), "logos:testnet:e72240617cdefc92c4f7ec302bbc0127e74ea426ec5680fcea4ba3058071c834");
    h.ports.answer("get_membership_state", ok(fixture("miner-messaging-active.json")));
    CHECK_EQ(h.st().value("rln").toString(), "active");
    CHECK(!h.st().value("desk").toObject().value("offered").toBool());
}

TEST("RLN unreadable: unknown, never shown as missing (G8)")
{
    Harness h;
    h.connected();
    h.engine.pollRln();
    h.ports.answer("get_membership_state", err("timeout"));
    CHECK_EQ(h.st().value("rln").toString(), "unknown");
    CHECK(!h.st().value("desk").toObject().value("offered").toBool());
    rlnRead(h, R"({"error":{"class":"not_ready","kind":"locked"}})");
    CHECK_EQ(h.st().value("rln").toString(), "unknown");
}

TEST("RLN never read before the node is connected")
{
    Harness h;
    h.engine.startUp();
    h.engine.pollRln();
    CHECK_EQ(h.ports.count("get_membership_state"), 0);
}

TEST("refused: RLN missing, the Desk is offered; asking sends the pinned allocator request")
{
    Harness h;
    h.connected();
    rlnRead(h, fixture("sneg-alloc-refused-bad-pow.json"));
    CHECK_EQ(h.st().value("rln").toString(), "notActive");
    CHECK(h.st().value("desk").toObject().value("offered").toBool());
    const QJsonObject r = h.engine.askDesk(app());
    CHECK(r.value("ok").toBool());
    CHECK_EQ(h.st().value("desk").toObject().value("state").toString(), "asking");
    CHECK(!h.st().value("desk").toObject().value("offered").toBool());  // not twice
    const FakePorts::Call* c = h.ports.last("register_membership");
    CHECK(c != nullptr);
    if (!c) return;
    CHECK(c->args.value(2).contains("\"allocator_peer_id\""));
    CHECK(c->args.value(2).contains("16Uiu2HAm8joneAQcg39oXopPvNpNPDdYdcWTu3YUdmqHKWBMa8xi"));
    CHECK(c->args.value(2).contains("feedback-pow"));
    // a second ask while one is in flight is refused
    CHECK(!h.engine.askDesk(app()).value("ok").toBool());
    CHECK_EQ(h.ports.count("register_membership"), 1);
}

TEST("refused: the allocator refuses; its own words are shown, and the Desk can be asked again")
{
    Harness h;
    h.connected();
    rlnRead(h, R"({"registry_id":"r","state":"unknown"})");
    h.engine.askDesk(app());
    h.ports.answer("register_membership", ok(R"({"state":"pending"})"));
    CHECK_EQ(h.st().value("desk").toObject().value("state").toString(), "pending");
    // the next read reports the allocator's refusal
    rlnRead(h, fixture("sneg-alloc-refused-bad-pow.json"));
    const QJsonObject d = h.st().value("desk").toObject();
    CHECK_EQ(d.value("state").toString(), "failed");
    CHECK_EQ(d.value("reason").toString(), "proof of work below this allocator's price: 0 of 20 bits");
    CHECK(d.value("offered").toBool());
}

TEST("refused: register_membership itself fails; the call's error is the reason")
{
    Harness h;
    h.connected();
    rlnRead(h, R"({"registry_id":"r","state":"failed"})");
    h.engine.askDesk(app());
    h.ports.answer("register_membership", err("timeout"));
    CHECK_EQ(h.st().value("desk").toObject().value("state").toString(), "failed");
    CHECK_EQ(h.st().value("desk").toObject().value("reason").toString(), "timeout");
}

TEST("the Desk's grant: active once the membership reads active")
{
    Harness h;
    h.connected();
    rlnRead(h, R"({"registry_id":"r","state":"failed"})");
    h.engine.askDesk(app());
    h.ports.answer("register_membership", ok(R"({"state":"pending"})"));
    rlnRead(h, fixture("miner-messaging-active.json"));
    CHECK_EQ(h.st().value("desk").toObject().value("state").toString(), "active");
    CHECK_EQ(h.st().value("rln").toString(), "active");
}

TEST("refused: asking the Desk with a live or unknown membership is not offered")
{
    Harness h;
    h.connected();
    CHECK_EQ(h.engine.askDesk(app()).value("error").toString(), "not_offered");  // never read
    rlnRead(h, fixture("miner-messaging-active.json"));
    CHECK_EQ(h.engine.askDesk(app()).value("error").toString(), "not_offered");
    CHECK_EQ(h.ports.count("register_membership"), 0);
}

// ---- who may ask the Desk (G1, G2) ----

// An offered Desk, so any refusal below is the caller check and nothing else.
static void offered(Harness& h)
{
    h.connected();
    rlnRead(h, fixture("sneg-alloc-refused-bad-pow.json"));
}

TEST("refused: another module asks the Desk; nothing is requested, the offer stays")
{
    Harness h;
    offered(h);
    CHECK(h.st().value("desk").toObject().value("offered").toBool());
    for (const char* other : {"rln_ui_backend", "chat_module", "feedback_ui", "feedback_core", "feedback_ui_backend2"}) {
        const QJsonObject r = h.engine.askDesk(module(other));
        CHECK(!r.value("ok").toBool());
        CHECK_EQ(r.value("error").toString(), "caller_not_allowed");
        CHECK_EQ(r.value("caller").toString(), QStringLiteral("module:") + other);
    }
    CHECK_EQ(h.ports.count("register_membership"), 0);
    CHECK_EQ(h.st().value("desk").toObject().value("state").toString(), "");
    CHECK(h.st().value("desk").toObject().value("offered").toBool());
    // feedback_ui's backend still can
    CHECK(h.engine.askDesk(app()).value("ok").toBool());
    CHECK_EQ(h.ports.count("register_membership"), 1);
}

TEST("refused: a caller the host could not name fails closed (G2)")
{
    Harness h;
    offered(h);
    for (const fblogic::Caller& c : {fblogic::Caller{"unknown", ""}, fblogic::Caller{"", ""},
                                     fblogic::Caller{"module", ""}, fblogic::Caller{"sideways", "feedback_ui_backend"}}) {
        const QJsonObject r = h.engine.askDesk(c);
        CHECK(!r.value("ok").toBool());
        CHECK_EQ(r.value("error").toString(), "caller_unknown");
    }
    CHECK_EQ(h.ports.count("register_membership"), 0);
}

TEST("refused: the host, an operator or a derived identity is not feedback_ui")
{
    Harness h;
    offered(h);
    CHECK_EQ(h.engine.askDesk({"host", ""}).value("error").toString(), "caller_not_allowed");
    CHECK_EQ(h.engine.askDesk({"host", ""}).value("caller").toString(), "host");
    // the right name under another arm is still not the module
    CHECK_EQ(h.engine.askDesk({"operator", "feedback_ui_backend"}).value("error").toString(), "caller_not_allowed");
    CHECK_EQ(h.engine.askDesk({"derived", ""}).value("error").toString(), "caller_not_allowed");
    CHECK_EQ(h.ports.count("register_membership"), 0);
}

TEST("refused: the caller is checked before anything else, even when nothing is offered")
{
    Harness h;
    h.connected();
    rlnRead(h, fixture("miner-messaging-active.json"));  // nothing to offer
    CHECK_EQ(h.engine.askDesk(module("chat_module")).value("error").toString(), "caller_not_allowed");
    CHECK_EQ(h.engine.askDesk({"unknown", ""}).value("error").toString(), "caller_unknown");
    CHECK_EQ(h.engine.askDesk(app()).value("error").toString(), "not_offered");
}

// ---- events ----

TEST("status_changed fires on a change, not on every poll")
{
    Harness h;
    h.connected();
    const int n = h.statusEvents;
    h.poll("Connected");
    h.poll("Connected");
    CHECK_EQ(h.statusEvents, n);
    h.submitQuick();
    CHECK(h.statusEvents > n);
    CHECK_EQ(h.lastStatus.value("sending").toInt(), 1);
}

int main() { return check::runAll(); }
