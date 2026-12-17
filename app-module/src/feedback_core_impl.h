#pragma once

#include <memory>
#include <string>

#include "logos_module_context.h"

// feedback_core: everything behind the Basecamp Feedback app's screen. feedback_ui's view sends
// user actions and renders what this module reports; it calls no other module.
//
// It owns the delivery node (create it with the logos.test preset, or adopt the one another app
// made), seals each response to the Feedback Desk (libsodium crypto_box_seal, anonymous sender),
// sends it over Logos Messaging and counts it sent only when delivery confirms it. Refused or
// failed sends wait in a queue kept in this module's data folder and are retried. It reads the
// Messaging RLN membership (read-only: getting one is rln_module's job, not this module's).
//
// The JSON shapes are part of the contract (feedback_ui's backend reads them); see status().
class FeedbackCoreImpl : public LogosModuleContext
{
public:
    FeedbackCoreImpl();
    ~FeedbackCoreImpl() override;

    /// The app's state as JSON: {connection: connected|disconnected|unknown, node_ready: bool
    /// (connected at least once), network: ok|checking|wrongNetwork|unreachable, after_restart:
    /// bool (blocked again after the advised restart), can_send: bool (node up and network ok),
    /// node: {state: starting|retrying|up|adopted|failed, try, tries, error?} (bringing the node up:
    /// a refused createNode/start is tried again up to `tries` times; failed means no send),
    /// rln: active|notActive|unknown|off, queued, sending, unconfirmed: counts, refusal?: {kind:
    /// rln|rate|notConnected|other, detail}, outbox: {<id>: queued|sending|sent|unconfirmed} for this session's responses}.
    /// Only "sent" means delivery confirmed it.
    std::string status();

    /// Check, seal and send one response. form_json: {kind: "quick", title?, topic?, message?,
    /// public_share?, build?} or {kind: "questionnaire", answers: {q1: 1-5, q2?..}, public_share?,
    /// build?}; any other field is refused. Answers {ok: true, id, ref (the FB-XXXX reference code),
    /// state: sending|queued} or {ok: false, error: not_json|not_object|unknown_field:<k>|bad_kind|
    /// bad_type:<k>|too_long:<k>|unknown_topic|empty|bad_rating|too_many_answers|too_large|seal_failed}.
    std::string submit(const std::string& form_json);

logos_events:
    /// The status() snapshot changed.
    void status_changed(const std::string& status_json);
    /// Delivery confirmed response <id>: it reached the network.
    void sent(const std::string& id);
    /// An attempt to send response <id> was refused or failed; it is queued again and retried.
    void failed(const std::string& id, const std::string& reason);

protected:
    void onContextReady() override;

private:
    struct Runtime;
    std::unique_ptr<Runtime> m_rt;
};
