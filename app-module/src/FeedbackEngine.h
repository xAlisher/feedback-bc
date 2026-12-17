#pragma once

// Everything behind the Feedback app's screen, as a state machine with its I/O behind Ports, so
// tests/engine_test.cpp drives it with fake modules and a fake clock. feedback_core_impl.cpp wires
// the real Ports (typed delivery_module / rln_module calls), the timers and the delivery events.
//
// What it owns (it used to live in feedback_ui's Main.qml):
//   - the delivery node: create it with the logos.test preset, or adopt the one another app made
//     (never start() a node it did not create), and read its connection, network and RLN state;
//   - every response: check the form, seal it to the Desk, send it, and count it sent only when
//     delivery confirms it (messagePropagated / messageSent, or messageError "NotStored");
//     refused or failed sends wait in a persisted queue and are retried; a send with no answer in
//     60 s is reported unconfirmed and never resent (the Desk would get it twice);
//   - the Messaging RLN membership, read-only.

#include "FeedbackLogic.h"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QVariant>

#include <functional>

namespace fbengine {

// One module call's answer: ok + value, or the error text (a call error or the module's own).
struct Answer {
    bool ok = false;
    QVariant value;
    QString error;
};

class Ports {
public:
    using Reply = std::function<void(const Answer&)>;
    virtual ~Ports() = default;
    // delivery_module
    virtual void createNode(const QString& config, Reply reply) = 0;
    virtual void start(Reply reply) = 0;
    virtual void connectionStatus(Reply reply) = 0;
    virtual void rlnState(Reply reply) = 0;
    virtual void nodeInfo(const QString& id, Reply reply) = 0;
    virtual void send(const QString& topic, const QByteArray& payload, Reply reply) = 0;
    // rln_module (value: the answer's JSON text)
    virtual void membershipState(const QString& registryId, const QString& rlnIdentifier, Reply reply) = 0;
    // crypto_box_seal to the Desk key; empty with *error set on failure
    virtual QByteArray seal(const QByteArray& plaintext, QString* error) = 0;
    // the module's own small state file (queue + restart advice), "" when there is none
    virtual QString loadState() = 0;
    virtual void saveState(const QString& json) = 0;
    virtual qint64 nowMs() = 0;
    virtual quint32 random() = 0;
};

class Engine {
public:
    static constexpr qint64 kNoAnswerMs = 30000;
    static constexpr qint64 kConfirmTimeoutMs = 60000;
    // Bringing the node up: tries in all, and the wait before try 2, 3, 4, 5 (F-146).
    static constexpr int kNodeTries = 5;
    static constexpr qint64 kNodeBackoffMs[kNodeTries - 1] = {1000, 2000, 4000, 8000};

    explicit Engine(Ports& ports);

    // Called when the snapshot changed, and when delivery confirmed or gave up on one response.
    std::function<void(const QJsonObject& status)> onStatusChanged;
    std::function<void(const QString& id)> onSent;
    std::function<void(const QString& id, const QString& reason)> onFailed;

    // Load the queue, create or adopt the delivery node.
    void startUp();
    // Timers (the impl runs them): delivery state every 1.5 s, RLN every 10 s, the queue every 4 s.
    void pollDelivery();
    void pollRln();
    void housekeeping();

    // The API feedback_core offers (see feedback_core_impl.h for the shapes).
    QJsonObject status() const;
    QJsonObject submit(const QString& formJson);

    // delivery_module events (data[0] is the message hash in 0.4)
    void messageConfirmed(const QString& hash);
    void messageError(const QString& hash, const QString& kind, const QString& error);

private:
    enum class State { Queued, Submitting, InFlight, Sent, Unconfirmed };
    struct Item {
        QString id, ref, topic;
        QByteArray sealedB64;  // base64(crypto_box_seal(json)), the bytes delivery sends
        qint64 sentAt = 0;
        QString hash, reason;
        State state = State::Queued;
    };

    // The node: starting (a try is out), retrying (waiting for the next), up (ours, started),
    // adopted (another app's), failed (out of tries: no send, the reason is in the status).
    enum class NodeState { Starting, Retrying, Up, Adopted, Failed };
    void bringUp();
    void nodeTryFailed(const QString& error);
    bool nodeUsable() const { return m_node == NodeState::Up || m_node == NodeState::Adopted; }
    bool sendable() const { return nodeUsable() && fblogic::canSend(m_network); }
    void trySend(const QString& id);
    void flushQueue();
    void checkInflight();
    void readNodeFacts();
    void reclassify();
    void updateAdvice();
    void persist();
    void changed();
    QString itemIdForHash(const QString& hash) const;
    int countIn(State s) const;

    Ports& m_ports;
    bool m_started = false;
    // the node
    bool m_adopted = false;
    NodeState m_node = NodeState::Starting;
    bool m_created = false;   // createNode answered ok: a retry only starts it
    int m_nodeTry = 0;        // tries made so far
    qint64 m_nodeRetryAt = 0;
    QString m_nodeError;
    bool m_nodeReady = false;  // connected at least once: Send opens
    bool m_connected = false;
    bool m_statusPolling = false;
    QString m_rawConnection;
    qint64 m_lastAnswerAt = 0;
    int m_cluster = -1;
    QString m_nodePeer;
    bool m_readingFacts = false;
    QString m_network = QStringLiteral("checking");
    bool m_afterRestart = false;
    QString m_advisedPeer;
    // RLN
    QJsonObject m_rlnInfo;
    QString m_rln = QString::fromLatin1(fblogic::kUnknown);
    bool m_rlnChecking = false;
    // responses
    QList<Item> m_items;  // this session's, oldest first; queued ones are also persisted
    QString m_lastRefusal;
    QJsonObject m_lastEmitted;
};

}  // namespace fbengine
