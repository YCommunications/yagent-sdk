// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// VaultClient — the Analyst plugin's bridge to the paired
// Data Vault. Sits in front of PluginClient and exposes a synchronous
// "call this Vault capability, get the JSON-RPC result" surface, hiding
// envelope assembly, Y session id, and reply correlation from the LLM
// tool layer above.
//
// Wire shape:
//
//   Analyst → Vault, mcp.call (used by 4 of the 5 Vault tools):
//     {
//       "protocol":"y-agent/1",
//       "message_id":"<ULID>",
//       "capability":"mcp.call",
//       "content_type":"application/json",
//       "payload": <base64 of a JSON-RPC 2.0 request whose `params`
//                   carries `_server`, `name`, and `arguments`>,
//       "ttl":60,
//       "policy":{"allowed_tools":["<mcp_tool>"]}
//     }
//
//   Vault → Analyst (the response): same shape, with `reply_to` set to
//   the request's `message_id` and the payload base64-decoding to the
//   JSON-RPC response.
//
// Correlation: VaultClient hands every outbound a fresh message_id and
// parks a promise keyed on it. When PluginClient hands us an inbound
// Deliver via its deliver_hook_, we autodetect the envelope (JSON-only
// in this MVP — the receptacle defaults to JSON), pull `reply_to`, and
// fulfill the matching promise.
//
// Threading: call() blocks the calling lane (AgentTool::invoke is called
// from the per-session worker lane in the bridge). The deliver_hook runs
// on the y-llm-bridge dispatch thread; both share the in-flight map
// behind a mutex. No lane-affinity needed.
#pragma once

#include "y_llm_bridge/plugin_client.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace y_llm_bridge
{
    class YSamplingResponder;

    class VaultClient
    {
    public:
        struct Config
        {
            using SendTextFn = std::function<PluginClient::SendTextResult(
                const std::string &session_id,
                const std::string &text,
                const std::string &message_id,
                std::chrono::milliseconds timeout)>;

            // The session_id of the paired Analyst↔Vault Y session. Configured
            // by the operator (per the plan: "config-pinned session"); the
            // Analyst plugin must be bound to it via `yagent session bind`
            // before the first tool call lands.
            std::string vault_session_id;

            // Every Y session this envelope transport may use. The Vault session
            // above is added automatically; Remote MCP adds each interactive and
            // alert session. Replies are correlated globally by message_id.
            std::vector<std::string> bound_session_ids;

            // Default end-to-end deadline for every outbound envelope, in
            // seconds. Reused for envelope.ttl AND for the SDK-level wait on
            // the Vault's reply. 60s matches the plan's mcp.call default.
            std::uint32_t default_ttl_seconds = 60;

            // Cap on a single outbound payload BEFORE envelope wrapping. The
            // SDK rejects oversize tool args rather than letting the daemon
            // emit PayloadTooLarge mid-call. 256 KiB is plenty for a JSON-RPC
            // request whose arguments are short symbols + ints.
            std::size_t max_request_bytes = 256 * 1024;

            // How many whole Vault calls may be in flight at once (see the
            // inflight gate below). MUST match the Vault deployment: 1 for a
            // stock serial receptacle lane, up to the receptacle's
            // `lane_workers` when the Vault executes concurrently. Callers
            // beyond the bound queue here (delayed, never dropped — replies
            // correlate by message_id).
            std::uint32_t max_inflight = 1;

            // File the watch_id → origin-session route table is persisted to, so
            // a Vault alert still reaches the user's phone after the bridge
            // restarts (the Vault keeps the watch for up to 30 days). Empty ⇒
            // in-memory only. main.cpp places it next to the bridge config.
            std::string routes_path;

            // Test seam for the daemon SendText path. Production leaves this
            // empty and uses PluginClient::send_text.
            SendTextFn send_text;
        };

        // The plugin_client pointer must outlive this VaultClient. In normal
        // wire-up, both are owned by main.cpp via shared_ptr / RAII.
        VaultClient(std::shared_ptr<PluginClient> client, Config cfg);
        ~VaultClient();

        VaultClient(const VaultClient &) = delete;
        VaultClient &operator=(const VaultClient &) = delete;

        // Install the deliver_hook on the bound PluginClient. Call BEFORE
        // PluginClient::start(). Idempotent; the hook replaces any prior one.
        void wire_into(PluginClient &client);
        void set_sampling_responder(
            std::shared_ptr<YSamplingResponder> responder);

        // Invoked when the peer's DAEMON sends a plain-text notice on an envelope
        // session (e.g. "Plugin '<id>' is bound to this session but not currently
        // running"). The bridge uses it to unpublish that session's remote skills
        // immediately instead of waiting out health_failures ping timeouts.
        void set_peer_down_handler(std::function<void(const std::string &)> handler);

        // Outcome of one Vault call. `ok` distinguishes wire-level success
        // ("daemon shipped, Vault replied, envelope parsed") from logical
        // success ("the JSON-RPC body has no `error` field"). `response_json`
        // is the raw JSON-RPC body the Vault returned, exactly as it would
        // appear if the LLM were speaking MCP directly. `error` is empty on
        // wire-level success and carries a tag otherwise:
        //
        //   "not_paired"        — Vault session is not in the Paired phase
        //   "not_bound"         — Analyst plugin has no binding on the session
        //   "send_failed"       — daemon/relay rejected the SendText
        //   "ack_timeout"       — daemon never sent SendTextAck
        //   "reply_timeout"     — Vault didn't reply within the deadline
        //   "envelope_invalid"  — Vault's reply wasn't a y-agent/1 envelope
        //   "request_too_large" — args exceeded max_request_bytes
        //
        // Even on `ok=true`, callers should inspect `response_json` for a
        // JSON-RPC `"error":{...}` field — that means the Vault accepted the
        // envelope but the handler refused or failed.
        struct CallResult
        {
            bool ok = false;
            std::string response_json;
            std::string error;
        };

        // Issue one `mcp.call` envelope. `mcp_server` is the MCP server name
        // configured on the Vault side (e.g. "market"), `mcp_tool` is the
        // tool ("snapshot"), and `arguments_json` is the JSON object the
        // LLM produced for the tool call (passed through verbatim).
        CallResult call_mcp(const std::string &mcp_server,
                            const std::string &mcp_tool,
                            const std::string &arguments_json,
                            std::chrono::milliseconds timeout = std::chrono::seconds(60));

        // Forward an already-formed MCP JSON-RPC object through mcp.call on an
        // explicit Y session. A top-level `_server` selector is added because
        // tools/list, ping, and initialize do not necessarily have params.
        // `ttl` includes relay slack and is independent from the local wait.
        CallResult call_raw_over_y(
            const std::string &session_id,
            const std::string &mcp_server,
            const std::string &request_json,
            std::chrono::milliseconds timeout,
            std::uint32_t ttl_seconds);

        // Issue one native-capability envelope (used by vault_watch via
        // custom.watch — no _server / no JSON-RPC wrapping; the payload IS
        // the handler's argument object).
        CallResult call_custom(const std::string &capability,
                               const std::string &arguments_json,
                               bool requires_user_approval,
                               std::chrono::milliseconds timeout = std::chrono::seconds(60));

        // Remember where a watch originated so an unsolicited custom.alert
        // pushed back by the Vault can be forwarded to the visible phone ↔
        // Analyst session. The Vault also echoes notify_session_id in new
        // watch payloads; this map is the path for a strict receptacle
        // (trust_all_forwarders=false pins notify_session_id to the Vault
        // session), old rows, and handler replies that only include watch_id.
        // Persisted to Config::routes_path when set.
        void remember_watch_route(const std::string &watch_id,
                                  const std::string &origin_session_id);

        // Intercepts every Deliver on the Vault session. Returns true if the
        // Deliver was a Vault response and a pending call was completed (the
        // SDK then ack-replies to release the slot). Returns false otherwise
        // so the normal skill router gets a chance — e.g. a misrouted user
        // turn that happened to land on the Vault session id.
        PluginClient::DeliverHookResult on_vault_deliver(const agent::plugin::DeliverEvent &d);

    private:
        struct Pending
        {
            bool done = false;
            std::string session_id;
            CallResult result;
        };

        // Build the envelope JSON for one outbound. message_id is filled in
        // by mint_message_id; the returned string is the full envelope ready
        // to ship via PluginClient::send_text. `reply_to`, when non-empty,
        // is set on the envelope — this is how the approval round-trip's
        // second pass quotes the receptacle-minted confirm_token so the
        // PolicyEngine consumes it and the request actually executes.
        std::string build_envelope(const std::string &message_id,
                                   const std::string &capability,
                                   const std::string &payload_json,
                                   std::uint32_t ttl_seconds,
                                   bool requires_user_approval,
                                   const std::vector<std::string> &allowed_tools,
                                   const std::string &reply_to = {});

        // Inner workhorse — single envelope, single waiter.
        // `envelope_ttl_seconds` is written into the y-agent/1 envelope ttl field
        // (0 ⇒ cfg_.default_ttl_seconds). Keep it aligned with `timeout` so the
        // Vault does not expire a call the Analyst is still waiting on.
        CallResult dispatch(const std::string &capability,
                            const std::string &payload_json,
                            bool requires_user_approval,
                            const std::vector<std::string> &allowed_tools,
                            std::chrono::milliseconds timeout,
                            std::uint32_t envelope_ttl_seconds = 0,
                            const std::string &session_id = {});

        // Complete every call parked on `session_id` with `error`, without a
        // response body. Used when the peer's daemon reports out of band that the
        // Vault/receptacle cannot answer (plugin offline, queue full): those
        // notices carry no reply_to, so the waiters would otherwise burn their
        // whole timeout on a reply that will never arrive.
        void fail_pending_on_session(const std::string &session_id,
                                     const std::string &error);

        // Mint a 32-hex message id local to this VaultClient. Used as both
        // the envelope.message_id (for Vault correlation) and the SDK-level
        // SendText message_id (for daemon logs).
        std::string mint_message_id();

        bool handle_unsolicited_alert(const nlohmann::json &env);
        std::string render_alert_text(const nlohmann::json &env) const;

        std::shared_ptr<PluginClient> client_;
        Config cfg_;
        Config::SendTextFn send_text_;
        std::shared_ptr<YSamplingResponder> sampling_responder_;
        std::unordered_set<std::string> bound_session_ids_;
        std::function<void(const std::string &)> peer_down_handler_;

        // Bounds whole Vault calls: at most cfg_.max_inflight envelopes are in
        // flight to the Vault at a time (a counting gate, not a mutex — with
        // max_inflight=1 this degenerates to the old strict serialisation).
        // Concurrent turns beyond the bound queue on inflight_cv_ BEFORE their
        // reply deadline starts, so they can never over-fill the Vault's
        // per-session lane queue and trip each other's reply_timeout. The gate
        // spans the full dispatch() (send + wait, including the approval
        // round-trip's second pass). Distinct from mu_ (which guards the
        // pending_ map and is taken by the reply path), so the reply that
        // releases a waiter never contends with this gate — no deadlock.
        std::mutex inflight_mu_;
        std::condition_variable inflight_cv_;
        std::unordered_map<std::string, std::uint32_t> inflight_by_session_;

        std::mutex mu_;
        std::condition_variable cv_;
        std::unordered_map<std::string,std::shared_ptr<Pending>> pending_;
        struct WatchRoute
        {
            std::string session_id;
            std::uint64_t saved_at = 0; // unix seconds; drives retention
        };
        void load_routes();
        void save_routes_locked(); // caller holds route_mu_

        std::mutex route_mu_;
        std::unordered_map<std::string, WatchRoute> watch_routes_;
        std::atomic<std::uint64_t> counter_{0};
    };

} // namespace y_llm_bridge
