// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PolicyEngine — enforces the receptacle's host-side ceiling on every
// envelope before a handler ever sees it.
//
// Three concerns:
//
//   1. **Allowlist intersection.** The receptacle's config carries a global
//      tool ceiling and each handler may carry its own. The router uses
//      intersect_tools() to compute the EFFECTIVE allowed_tools list per
//      call: handler-ceiling ∩ envelope.policy.allowed_tools ∩
//      global-ceiling. Empty effective list ⇒ deny.
//
//   2. **TTL.** check_ttl() compares envelope.ttl_seconds + envelope creation
//      time (best-effort: we use ctx.received_at_ms as a proxy when the
//      envelope itself doesn't carry a timestamp) against ctx.expires_at_ms.
//      Past either deadline ⇒ deny. The router maps this to status=Expired
//      and emits a y-agent/1 error envelope back.
//
//   3. **User intent confirmation (NOT a security boundary).** If
//      env.policy.requires_user_approval is true (or the capability is in
//      always_require_approval), the engine issues a one-shot confirm
//      token, persists the pending request, and tells the router to reply
//      with status=PendingApproval. The peer then resubmits with an
//      envelope whose `reply_to` quotes the confirm token; check_approval()
//      consumes the token on that second pass.
//
//      DESIGN NOTE — this is BY DESIGN a self-approval round-trip. The same
//      peer that requested the action receives the token and replays it.
//      Its purpose is to confirm USER INTENT before creating a long-lived
//      background task (e.g. a watch that pushes alerts for hours)
//      — NOT to protect against a malicious paired peer. The peer is
//      already trusted to that extent by virtue of being paired AND bound
//      to the receptacle. The "operator-in-the-loop" daemon hook is
//      deferred and would be required for capabilities that genuinely need
//      out-of-band consent (shell.request, payment.intent). Until then,
//      those capabilities should not be exposed to peers the operator does
//      not personally trust to confirm their own actions.
#pragma once

#include "y_agent_receptacle/envelope.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace y_agent_receptacle
{
    struct EffectiveTools
    {
        // Tools the handler is permitted to use for THIS call. Computed as the
        // intersection of three lists; see PolicyEngine::intersect_tools.
        std::vector<std::string> allowed;
        // True if the host's ceiling has any restriction at all. False ⇒ no
        // policy ever restricted tools (handler is fully open). Used by the
        // router to suppress noisy audit lines when nothing was narrowed.
        bool enforced = false;
        // True if the intersection produced an empty set even though the
        // envelope requested at least one tool — i.e. "your tool list was
        // pruned to nothing by host policy". Distinct from "envelope didn't
        // care" so the router can return a specific deny reason.
        bool empty_after_narrow = false;
    };

    // Reasons check_*() can deny. Returned alongside a free-text detail so the
    // caller can include the literal reason in the y-agent/1 error envelope.
    enum class PolicyVerdict : std::uint8_t
    {
        Allow = 0,
        DenyExpired = 1,
        DenyToolsNarrowed = 2,
        DenyApprovalNeeded = 3,
        DenyApprovalRefused = 4,
        DenyMalformedApproval = 5,
    };

    const char *verdict_label(PolicyVerdict v);

    class PolicyEngine
    {
    public:
        struct Config
        {
            // Capabilities that always require approval regardless of envelope
            // contents. Defaults populated by the constructor for the riskiest
            // labels in the security model.
            std::vector<std::string> always_require_approval;
            // Max number of pending approval tokens kept in memory. Beyond this,
            // the oldest token is evicted (and its envelope dropped) so the
            // engine never grows unboundedly under an attacking peer.
            std::size_t max_pending = 256;
            // Per-token TTL — a confirm envelope referencing a token older
            // than this is rejected as MalformedApproval (token forgotten).
            // Stored in milliseconds so tests can use sub-second windows; the
            // JSON config exposes only `approval_ttl_seconds` for operators.
            std::chrono::milliseconds approval_ttl = std::chrono::minutes(10);
        };

        PolicyEngine();
        explicit PolicyEngine(Config cfg);

        // Pure function — no state. Inputs:
        //   * handler_ceiling: handler->allowed_tools_ceiling()
        //   * envelope_tools : env.policy.allowed_tools
        //   * global_ceiling : router config
        // Output: effective set + flags. An empty handler_ceiling means "no
        // per-handler restriction"; the global ceiling and envelope still apply.
        static EffectiveTools intersect_tools(
            const std::vector<std::string> &handler_ceiling,
            const std::vector<std::string> &envelope_tools,
            const std::vector<std::string> &global_ceiling);

        // TTL check. now_ms is the dispatch-time clock (epoch ms). Returns a
        // verdict + an optional human-readable detail string.
        PolicyVerdict check_ttl(const Envelope &env,
                                std::uint64_t received_at_ms,
                                std::uint64_t expires_at_ms,
                                std::uint64_t now_ms,
                                std::string *detail = nullptr) const;

        // Approval gating. Returns:
        //   * Allow                — proceed (no approval required, or the
        //                            envelope quotes a valid unused confirm token).
        //   * DenyApprovalNeeded   — hold the request; the caller must reply
        //                            PendingApproval. `confirm_token_out` is
        //                            populated with a fresh token.
        //   * DenyMalformedApproval — envelope.reply_to looks like a token but
        //                             is unknown / expired / already used /
        //                             bound to a different payload or session.
        //
        // Tokens are bound to (capability, session_id, payload fingerprint) so a
        // peer cannot change watch params / notify_session_id between pending
        // and confirm. `session_id` may be empty only in tests.
        PolicyVerdict check_approval(const Envelope &env,
                                     const std::string &capability,
                                     const std::string &session_id,
                                     std::string &confirm_token_out,
                                     std::string *detail = nullptr);

        // Test affordance — count of currently-pending confirm tokens.
        std::size_t pending_count() const;

        // Test affordance — manually inject a known token bound to a specific
        // capability (+ optional session/payload fingerprint). The token is
        // consumed on the next check_approval call with matching bindings. An
        // empty capability is rejected.
        void inject_pending(std::string token,
                            std::string bound_capability,
                            std::chrono::seconds ttl_override =
                                std::chrono::seconds::zero(),
                            std::string session_id = {},
                            std::string payload_fp = {});

    private:
        struct Pending
        {
            std::string capability;
            std::string session_id;
            std::string payload_fp;
            std::chrono::steady_clock::time_point expires_at;
        };

        bool capability_requires_approval(const std::string &capability) const;
        std::string mint_token();
        void evict_expired_locked();

        Config cfg_;
        std::unordered_set<std::string> always_require_;
        mutable std::mutex mu_;
        std::unordered_map<std::string, Pending> pending_;
    };
} // namespace y_agent_receptacle
