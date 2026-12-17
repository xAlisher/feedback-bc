#pragma once

// Pure decisions behind the Feedback app, ported from feedback_ui's net.js, rln.js and gift.js
// (feedback_ui <= 0.2.8), plus the form check the Desk applies. Qt Core only, no Logos SDK, no I/O,
// so tests/logic_test.cpp checks every case alone. FeedbackEngine makes the calls and keeps state.
//
// Scope: delivery_module >= 0.4 (Testnet v0.4, Basecamp 0.4.x). The delivery 0.3 paths of net.js
// (preset spelled out, the 0.3 RLN send gate, the generation probe) are gone: this module is built
// for the 0.4 host and does not load on 0.3.

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVariant>

namespace fblogic {

// ---- the wire to the Feedback Desk (unchanged from feedback_ui 0.2.x) ----
inline constexpr const char* kQuickTopic = "/logos-feedback/1/quick/json";
inline constexpr const char* kQuestionnaireTopic = "/logos-feedback/1/questionnaire/json";
inline constexpr int kTestnetCluster = 2;
// Same limits as feedback_desk/feedback_common.py LIMITS.
inline constexpr int kTitleMax = 120;
inline constexpr int kMessageMax = 2000;
inline constexpr int kAnswerMax = 1000;
inline constexpr int kMaxAnswers = 10;
inline constexpr int kBuildMax = 64;
inline constexpr int kPayloadMaxBytes = 8192;
const QStringList& topics();  // home, app, package-manager, node, wallet, delivery, messaging, onboarding, other

// ---- the node ----
// createNode config: the plain logos.test preset (Testnet v0.4 fleet, relay + Mix RLN on).
QString nodeConfig();
// createNode refused because another module created the node first.
bool isAlreadyInitialized(const QString& error);
// "enr:-K24..." -> cluster id from the ENR's "rs" entry, or -1 when it can't be read.
int clusterFromEnr(const QString& enr);
// rlnState's value (object or JSON text) -> its "state" name, "" when unreadable.
QString rlnStateName(const QVariant& value);
// getConnectionStatus' value says the node is connected (Connected, PartiallyConnected).
bool isConnected(const QString& connectionStatus);

// The node, classified: "ok" | "checking" | "wrongNetwork" | "unreachable".
struct NodeFacts {
    int cluster = -1;       // from the ENR, -1 unknown
    bool noAnswer = false;  // delivery hasn't answered a status call for a while
};
QString classify(const NodeFacts& f);
bool canSend(const QString& network);  // only a verified "ok" lets a send through (G2)
// Advised a restart on one node, blocked again on a different one: the restart didn't help.
bool isLoop(const QString& advisedPeer, const QString& currentPeer);

// A refused or failed send, sorted: "rln" | "rate" | "notConnected" | "other".
QString refusalKind(const QString& error);
// messageError kind "NotStored": it reached the network, only no store node confirmed it.
bool errorReachedNetwork(const QString& kind);

// ---- the Messaging RLN membership (read-only) ----
inline constexpr const char* kActive = "active";
inline constexpr const char* kNotActive = "notActive";
inline constexpr const char* kUnknown = "unknown";
inline constexpr const char* kOff = "off";
QJsonObject stateObject(const QVariant& rlnStateValue);  // {} when unreadable
struct Scope {
    QString registryId;
    QString rlnIdentifier;
};
Scope scope(const QJsonObject& rlnState);
// The status before asking rln_module; an empty string means "ask".
QString statusBeforeQuery(const QJsonObject& rlnState, bool nodeCreated);
// active | notActive | unknown, from a get_membership_state answer (JSON text).
QString statusFromMembership(const QString& answer);

// ---- the Feedback Desk's allocator (a membership the Desk pays for) ----
struct Allocator {
    QString peerId;
    QString multiaddr;
    QString authType;
    QString authProvider;
    int bits = 0;
    QString rateLimit;
};
// Pinned here, never taken from a caller (G1).
const Allocator& deskAllocator();
// Offer to ask only on a readable answer with no live membership and nothing in flight.
bool canAsk(const QString& membershipAnswer);
// rln_module.register_membership's options_json (RegistryOptions, strings only).
QString registerOptions(const Allocator& a = deskAllocator());

// Who called an API method, as the host reported it for that call (logos::currentCaller():
// token-bound, see logos-protocol logos_caller_scope.h). kind: unknown | host | module | derived |
// operator; name only for module and operator.
struct Caller {
    QString kind;
    QString name;
};
// The one caller that may ask the Feedback Desk: feedback_ui's backend module. feedback_ui's view
// calls no module; its backend runs as the core module "<app>_backend" and calls on its behalf.
constexpr const char* kDeskAskCaller = "feedback_ui_backend";
// "" when `c` may ask the Desk. Otherwise caller_unknown (the host could not name the caller:
// fail closed) or caller_not_allowed (any other module, the host, an operator).
QString deskAskRefusal(const Caller& c);
// "module:<name>", "host", "unknown", ...: for the refusal answer and the log.
QString describe(const Caller& c);
struct Outcome {
    QString state;  // active | pending | failed | unknown
    QString reason;  // the allocator's or the module's own words, "" when none
};
Outcome outcome(const QString& answer);

// ---- the form ----
// What the view sends: {kind:"quick", title?, topic?, message?, public_share?, build?} or
// {kind:"questionnaire", answers:{q1:1..5, q2?, q3?, q4?}, public_share?, build?}.
// Returns the payload to seal (the form, checked; v/ts/ref are added by the engine), or an empty
// object with *error set to a code: not_json | not_object | unknown_field:<k> | bad_kind |
// bad_type:<k> | too_long:<k> | unknown_topic | empty | bad_rating | too_many_answers.
QJsonObject checkForm(const QString& formJson, QString* error);
// The content topic a checked payload goes to.
QString topicFor(const QJsonObject& payload);
// "FB-" + 4 characters from an unambiguous alphabet, from 4 random numbers.
QString referenceCode(quint32 r0, quint32 r1, quint32 r2, quint32 r3);

}  // namespace fblogic
