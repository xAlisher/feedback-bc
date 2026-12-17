#include "FeedbackEngine.h"

#include <QJsonArray>
#include <QJsonDocument>

using namespace fblogic;

namespace fbengine {

namespace {

QString compact(const QJsonObject& o) { return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)); }

bool knownTopic(const QString& t)
{
    return t == QLatin1String(kQuickTopic) || t == QLatin1String(kQuestionnaireTopic);
}

}  // namespace

Engine::Engine(Ports& ports)
    : m_ports(ports)
{
}

// ---- start-up: the queue, then the node ----

void Engine::startUp()
{
    if (m_started) return;
    m_started = true;
    m_lastAnswerAt = m_ports.nowMs();
    const QJsonObject saved = QJsonDocument::fromJson(m_ports.loadState().toUtf8()).object();
    m_advisedPeer = saved.value(QLatin1String("advice_node")).toString();
    for (const QJsonValue& v : saved.value(QLatin1String("queue")).toArray()) {
        const QJsonObject o = v.toObject();
        Item it;
        it.id = o.value(QLatin1String("id")).toString();
        it.ref = o.value(QLatin1String("ref")).toString();
        it.topic = o.value(QLatin1String("topic")).toString();
        it.sealedB64 = o.value(QLatin1String("sealed")).toString().toLatin1();
        // Only what this module wrote: a known topic and a sealed payload. Anything else stays put.
        if (it.id.isEmpty() || !knownTopic(it.topic) || it.sealedB64.isEmpty()
            || QByteArray::fromBase64(it.sealedB64, QByteArray::AbortOnBase64DecodingErrors).isEmpty())
            continue;
        m_items.append(it);
    }
    bringUp();
    changed();
}

void Engine::bringUp()
{
    m_ports.createNode(nodeConfig(), [this](const Answer& a) {
        if (!a.ok && isAlreadyInitialized(a.error)) m_adopted = true;  // another app's config, not ours
        // Start only a node we created. Its owner starts an adopted one: a second start() while the
        // owner's is running crashed delivery for every app (Basecamp 0.3.2 + delivery 0.3.3).
        if (!m_adopted) m_ports.start([](const Answer&) {});
        changed();
    });
}

// ---- the node, polled ----

void Engine::pollDelivery()
{
    if (!m_started || m_statusPolling) return;
    m_statusPolling = true;
    m_ports.connectionStatus([this](const Answer& a) {
        if (a.ok && a.value.isValid() && !a.value.toString().isEmpty()) {
            m_rawConnection = a.value.toString();
            m_lastAnswerAt = m_ports.nowMs();
            m_connected = isConnected(m_rawConnection);
            if (m_connected) m_nodeReady = true;
        }
        m_ports.rlnState([this](const Answer& r) {
            m_statusPolling = false;
            if (r.ok) m_rlnInfo = stateObject(r.value);
            // RLN off, or not Ready yet, is known without asking rln_module.
            const QString before = statusBeforeQuery(m_rlnInfo, m_nodeReady);
            if (!before.isEmpty()) m_rln = before;
            readNodeFacts();
            reclassify();
        });
    });
}

void Engine::readNodeFacts()
{
    if (!m_nodeReady || m_readingFacts) return;
    if (m_cluster >= 0 && (!m_adopted || !m_nodePeer.isEmpty())) return;
    m_readingFacts = true;
    m_ports.nodeInfo(QStringLiteral("ENR"), [this](const Answer& e) {
        if (e.ok) m_cluster = clusterFromEnr(e.value.toString());
        if (!m_adopted || !m_nodePeer.isEmpty()) {
            m_readingFacts = false;
            reclassify();
            return;
        }
        // A node another app created: its peer id tells one Basecamp run from the next (#6).
        m_ports.nodeInfo(QStringLiteral("PeerId"), [this](const Answer& p) {
            m_readingFacts = false;
            if (p.ok) m_nodePeer = p.value.toString();
            reclassify();
        });
    });
}

void Engine::reclassify()
{
    m_network = classify({m_cluster, m_ports.nowMs() - m_lastAnswerAt > kNoAnswerMs});
    updateAdvice();
    changed();
}

// Remember the node we told the user to restart away from; blocked again on a different one means
// the restart didn't help, so the view stops advising it (#6).
void Engine::updateAdvice()
{
    const bool blocked = m_network == QLatin1String("wrongNetwork");  // not "unreachable": a restart is the fix there
    if (!blocked) {
        if (m_network == QLatin1String("ok") && !m_advisedPeer.isEmpty()) {
            m_advisedPeer.clear();
            persist();
        }
        m_afterRestart = false;
        return;
    }
    if (m_nodePeer.isEmpty()) return;
    if (isLoop(m_advisedPeer, m_nodePeer)) {
        m_afterRestart = true;
    } else if (m_advisedPeer.isEmpty()) {
        m_advisedPeer = m_nodePeer;
        persist();
    }
}

// ---- RLN (read-only) and the Desk ----

void Engine::pollRln()
{
    // Only with a node: reading never brings messaging up by itself.
    if (!m_started || m_rlnChecking || !m_nodeReady) return;
    const QString before = statusBeforeQuery(m_rlnInfo, m_nodeReady);
    if (!before.isEmpty()) {
        m_rln = before;
        changed();
        return;
    }
    m_rlnChecking = true;
    const Scope sc = scope(m_rlnInfo);
    m_ports.membershipState(sc.registryId, sc.rlnIdentifier, [this](const Answer& a) {
        m_rlnChecking = false;
        if (!a.ok) {
            m_rlnAnswer.clear();
            m_rln = QString::fromLatin1(kUnknown);  // couldn't read: say nothing (G8)
        } else {
            m_rlnAnswer = a.value.toString();
            if (m_giftState == QLatin1String("pending")) noteGift(outcome(m_rlnAnswer));
            m_rln = statusFromMembership(m_rlnAnswer);
        }
        changed();
    });
}

bool Engine::deskOffered() const
{
    return m_rln == QLatin1String(kNotActive) && canAsk(m_rlnAnswer) && m_giftState != QLatin1String("asking")
        && m_giftState != QLatin1String("pending");
}

QJsonObject Engine::askDesk(const Caller& caller)
{
    // Only feedback_ui may spend the Desk's allocator (G1), and a caller the host can't name is
    // refused (G2). First, so a refusal says nothing about the membership.
    const QString refusal = deskAskRefusal(caller);
    if (!refusal.isEmpty())
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), refusal},
                {QStringLiteral("caller"), describe(caller)}};
    if (!deskOffered()) return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("not_offered")}};
    const Scope sc = scope(m_rlnInfo);
    if (sc.registryId.isEmpty() || sc.rlnIdentifier.isEmpty())
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("no_registry")}};
    m_giftState = QStringLiteral("asking");
    m_giftReason.clear();
    // feedback_core does the proof of work when rln_module's allocation client asks it
    // (produce_auth); the Desk checks it and pays on LEZ. "pending" at once, then the RLN reads
    // report active or failed.
    m_ports.registerMembership(sc.registryId, sc.rlnIdentifier, registerOptions(), [this](const Answer& a) {
        noteGift(a.ok ? outcome(a.value.toString()) : Outcome{QStringLiteral("failed"), a.error});
        changed();
        pollRln();
    });
    changed();
    return {{QStringLiteral("ok"), true}, {QStringLiteral("state"), m_giftState}};
}

void Engine::noteGift(const Outcome& o)
{
    m_giftState = o.state == QLatin1String("unknown") ? QStringLiteral("pending") : o.state;
    m_giftReason = o.reason;
}

// ---- responses ----

QJsonObject Engine::submit(const QString& formJson)
{
    QString error;
    QJsonObject payload = checkForm(formJson, &error);
    if (payload.isEmpty())
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}};
    Item it;
    it.ref = referenceCode(m_ports.random(), m_ports.random(), m_ports.random(), m_ports.random());
    payload.insert(QStringLiteral("v"), 1);
    payload.insert(QStringLiteral("ts"), static_cast<double>(m_ports.nowMs()));
    payload.insert(QStringLiteral("ref"), it.ref);
    const QByteArray plain = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    if (plain.size() > kPayloadMaxBytes)
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("too_large")}};
    const QByteArray sealed = m_ports.seal(plain, &error);
    if (sealed.isEmpty())
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("seal_failed")}};
    it.id = QStringLiteral("%1-%2").arg(m_ports.nowMs(), 0, 36).arg(m_ports.random() % 0xffffff, 6, 16, QLatin1Char('0'));
    it.topic = topicFor(payload);
    it.sealedB64 = sealed.toBase64();  // the wire: base64(crypto_box_seal(json)), as feedback_ui 0.2.x sent it
    m_items.append(it);
    persist();
    trySend(it.id);
    changed();
    const QString state = status().value(QLatin1String("outbox")).toObject().value(it.id).toString();
    return {{QStringLiteral("ok"), true}, {QStringLiteral("id"), it.id}, {QStringLiteral("ref"), it.ref},
            {QStringLiteral("state"), state}};
}

void Engine::trySend(const QString& id)
{
    if (!canSend(m_network)) return;  // G2: only a verified node takes a send
    for (Item& it : m_items) {
        if (it.id != id || it.state != State::Queued) continue;
        it.state = State::Submitting;
        m_ports.send(it.topic, it.sealedB64, [this, id](const Answer& a) {
            for (Item& x : m_items) {
                if (x.id != id || x.state != State::Submitting) continue;
                const QString hash = a.ok ? a.value.toString() : QString();
                if (hash.isEmpty()) {
                    // Refused outright (no event): it waits in the queue and is retried.
                    const QString why = a.error.isEmpty() ? QStringLiteral("no answer from messaging") : a.error;
                    x.state = State::Queued;
                    m_lastRefusal = why;
                    if (x.reason != why) {
                        x.reason = why;
                        if (onFailed) onFailed(id, why);
                    }
                } else {
                    m_lastRefusal.clear();
                    x.state = State::InFlight;
                    x.hash = hash;
                    x.sentAt = m_ports.nowMs();
                    persist();  // in flight: off the persisted queue, never sent twice
                }
                changed();
                return;
            }
        });
        return;
    }
}

void Engine::messageConfirmed(const QString& hash)
{
    const QString id = itemIdForHash(hash);
    for (Item& it : m_items) {
        if (it.id != id || (it.state != State::InFlight && it.state != State::Unconfirmed)) continue;
        it.state = State::Sent;
        it.reason.clear();
        changed();
        if (onSent) onSent(id);
        return;
    }
}

void Engine::messageError(const QString& hash, const QString& kind, const QString& error)
{
    if (errorReachedNetwork(kind)) {  // NotStored: the Desk gets it live; a resend would arrive twice
        messageConfirmed(hash);
        return;
    }
    const QString id = itemIdForHash(hash);
    for (Item& it : m_items) {
        if (it.id != id || it.state != State::InFlight) continue;
        const QString why = kind.isEmpty() ? error : kind + QStringLiteral(": ") + error;
        it.state = State::Queued;
        it.hash.clear();
        it.reason = why;
        m_lastRefusal = why;
        persist();
        changed();
        if (onFailed) onFailed(id, why);
        return;
    }
}

void Engine::housekeeping()
{
    if (!m_started) return;
    checkInflight();
    flushQueue();
}

// No confirmation in time: it may still arrive, so it is never resent (the Desk would get it
// twice); it is reported unconfirmed, and a late confirmation still counts.
void Engine::checkInflight()
{
    const qint64 now = m_ports.nowMs();
    bool any = false;
    for (Item& it : m_items) {
        if (it.state == State::InFlight && now - it.sentAt >= kConfirmTimeoutMs) {
            it.state = State::Unconfirmed;
            any = true;
        }
    }
    if (any) changed();
}

void Engine::flushQueue()
{
    if (!canSend(m_network)) return;
    QStringList queued;
    for (const Item& it : m_items)
        if (it.state == State::Queued) queued << it.id;
    for (const QString& id : queued) trySend(id);
    if (!queued.isEmpty()) changed();
}

QString Engine::itemIdForHash(const QString& hash) const
{
    if (hash.isEmpty()) return {};
    for (const Item& it : m_items)
        if (it.hash == hash) return it.id;
    return {};
}

int Engine::countIn(State s) const
{
    int n = 0;
    for (const Item& it : m_items) n += it.state == s;
    return n;
}

void Engine::persist()
{
    QJsonArray queue;
    for (const Item& it : m_items) {
        if (it.state != State::Queued && it.state != State::Submitting) continue;
        queue.append(QJsonObject{{QStringLiteral("id"), it.id},
                                 {QStringLiteral("ref"), it.ref},
                                 {QStringLiteral("topic"), it.topic},
                                 {QStringLiteral("sealed"), QString::fromLatin1(it.sealedB64)}});
    }
    m_ports.saveState(compact({{QStringLiteral("v"), 1},
                               {QStringLiteral("queue"), queue},
                               {QStringLiteral("advice_node"), m_advisedPeer}}));
}

// ---- the snapshot ----

QJsonObject Engine::status() const
{
    QJsonObject outbox;
    for (const Item& it : m_items) {
        const char* s = it.state == State::Queued         ? "queued"
                        : it.state == State::Sent          ? "sent"
                        : it.state == State::Unconfirmed   ? "unconfirmed"
                                                           : "sending";
        outbox.insert(it.id, QString::fromLatin1(s));
    }
    const QString connection = m_rawConnection.isEmpty() ? QStringLiteral("unknown")
                               : m_connected             ? QStringLiteral("connected")
                                                         : QStringLiteral("disconnected");
    QJsonObject s{
        {QStringLiteral("connection"), connection},
        {QStringLiteral("node_ready"), m_nodeReady},
        {QStringLiteral("network"), m_network},
        {QStringLiteral("after_restart"), m_afterRestart},
        {QStringLiteral("can_send"), canSend(m_network)},
        {QStringLiteral("rln"), m_rln},
        {QStringLiteral("desk"), QJsonObject{{QStringLiteral("offered"), deskOffered()},
                                             {QStringLiteral("state"), m_giftState},
                                             {QStringLiteral("reason"), m_giftReason}}},
        {QStringLiteral("queued"), countIn(State::Queued)},
        {QStringLiteral("sending"), countIn(State::Submitting) + countIn(State::InFlight)},
        {QStringLiteral("unconfirmed"), countIn(State::Unconfirmed)},
        {QStringLiteral("outbox"), outbox},
    };
    if (!m_lastRefusal.isEmpty())
        s.insert(QStringLiteral("refusal"), QJsonObject{{QStringLiteral("kind"), refusalKind(m_lastRefusal)},
                                                        {QStringLiteral("detail"), m_lastRefusal.left(160)}});
    return s;
}

void Engine::changed()
{
    const QJsonObject s = status();
    if (s == m_lastEmitted) return;
    m_lastEmitted = s;
    if (onStatusChanged) onStatusChanged(s);
}

}  // namespace fbengine
