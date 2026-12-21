// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PluginClient — the receptacle's side of the Y Agent plugin protocol (v1).
//
// Pared-down sibling of y_llm_bridge::PluginClient. The differences from
// the LLM bridge:
//
//   * A single CapabilityRouter owns ALL dispatch. There's no per-skill
//     `Skill` interface — the router's handlers are the routing units, and
//     the registered skills are computed from
//     CapabilityRouter::skill_descriptors().
//
//   * Dispatch parses the envelope, hands it to the router, and writes the
//     router's pre-encoded reply_wire to the daemon as ReplyText.
//
//   * AuditSink (router config) is wired to emit `Kind::Event` frames so
//     the daemon's per-session event log records every dispatch.
//
//   * Same per-session lanes, cancellation, ReplyAck tracking, heartbeat,
//     and reconnect behaviour as the LLM bridge so the receptacle inherits
//     the plugin protocol's hard-won correctness story unchanged.
//
// Threading: a dedicated protocol thread owns the connect / read /
// heartbeat loop. Each Deliver is handed to a per-session worker lane;
// a lane runs Config::lane_workers threads (default 1 ⇒ same-session
// Delivers execute serially, the historical behaviour; >1 lets them
// overlap — see Config::lane_workers), different sessions always run
// concurrently, and the protocol thread keeps heartbeating throughout.
#pragma once

#include "agent/plugin_proto.h"
#include "y_agent_receptacle/router.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace y_agent_receptacle
{
    // Relay hold time for agent-to-agent envelopes, as a unix-seconds deadline.
    // The daemon's default is 2h, sized for a phone that may be offline; a Vault
    // reply whose caller has already timed out is relay garbage, and an
    // unsolicited alert older than this is stale anyway. The bridge applies the
    // same 600s ceiling to its own envelopes.
    constexpr std::uint64_t kEnvelopeRelayTtlSeconds = 600;

    inline std::uint64_t envelope_relay_expiry()
    {
        return static_cast<std::uint64_t>(
                   std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count()) +
               kEnvelopeRelayTtlSeconds;
    }

    class PluginClient
    {
    public:
        // Heartbeat cadence MUST be tighter than the daemon's 60 s watchdog
        // (see desktop/agent/include/agent/plugin_server.h). 15 s leaves a 4x
        // safety margin under transient stalls.
        static constexpr auto kHeartbeatInterval = std::chrono::seconds(15);

        // Per-session lane queue depth — defence-in-depth against a daemon
        // that lifts its per-plugin in-flight cap.
        static constexpr std::size_t kMaxPendingPerSessionLane = 8;

        static constexpr std::chrono::seconds kReconnectBackoffs[] = {
            std::chrono::seconds(1),
            std::chrono::seconds(2),
            std::chrono::seconds(4),
            std::chrono::seconds(8),
            std::chrono::seconds(16),
        };
        static constexpr auto kReconnectBackoffMax = std::chrono::seconds(60);

        static constexpr auto kSessionLaneIdleTimeout = std::chrono::minutes(5);
        static constexpr auto kSessionLaneReapInterval = std::chrono::seconds(60);

        struct Config
        {
            // Path to yagentd-plugins.sock. Empty ⇒ default_socket().
            std::string socket_path;

            // plugin_id + plugin_token MUST match a plugins.json entry on the
            // daemon side. Token is the only authn factor.
            std::string plugin_id;
            std::string plugin_token;

            // Free identifiers echoed in Register; the daemon logs them.
            std::string sdk_name = "y-agent-receptacle";
            std::string sdk_version = agent::plugin::kSdkVersion;

            // Plugin-side advertised capabilities (max_in_flight, etc.).
            agent::plugin::PluginCapabilities capabilities;

            // Worker threads per session lane. 1 (the default) keeps the
            // original strictly-serial-per-session behaviour. Raising it lets
            // envelopes on the SAME session execute concurrently — the Vault
            // deployment wants this because all Analyst traffic arrives on the
            // single paired Analyst↔Vault session, so one slow mcp.call would
            // otherwise head-of-line-block every other tool call. Replies are
            // correlated by message_id (VaultClient parks a promise per id), so
            // out-of-order completion is safe for envelope traffic. Clamped to
            // [1, kMaxPendingPerSessionLane].
            std::size_t lane_workers = 1;

            // Test hooks.
            std::chrono::milliseconds heartbeat_interval =
                std::chrono::duration_cast<std::chrono::milliseconds>(kHeartbeatInterval);
            std::chrono::milliseconds register_timeout = std::chrono::seconds(5);
            std::chrono::milliseconds reconnect_initial = std::chrono::milliseconds(1000);
            std::chrono::milliseconds reply_ack_timeout = std::chrono::seconds(30);
        };

        PluginClient(Config cfg, std::shared_ptr<CapabilityRouter> router);
        ~PluginClient();

        PluginClient(const PluginClient &) = delete;
        PluginClient &operator=(const PluginClient &) = delete;

        bool start();
        void stop();
        bool running() const { return running_.load(); }

        std::uint64_t registrations() const { return registrations_.load(); }
        std::uint64_t heartbeats_sent() const { return heartbeats_sent_.load(); }

        // Reverse MCP replies must bypass the per-session lane: the lane may be
        // occupied by the original mcp.call while its upstream server waits for
        // this response. A consumed Deliver is acknowledged immediately.
        using PreLaneDeliverHook =
            std::function<bool(const agent::plugin::DeliverEvent &)>;
        void set_pre_lane_deliver_hook(PreLaneDeliverHook hook);

        static std::string default_socket();

        // Audit sink shim — wire this into CapabilityRouter::Config::audit so
        // every dispatch outcome flows out as a plugin Event frame. Returns
        // immediately if we have no live connection; the daemon's per-session
        // event log just misses the entry rather than blocking dispatch.
        void emit_audit_event(const AuditRecord &rec);

        // Outcome of send_text — exposes the daemon's SendTextAck verbatim so
        // callers can branch on the error tag (e.g. "not_bound" / "not_paired").
        struct SendTextResult
        {
            bool ok = false;        // true ⇔ daemon delivered to peer
            std::string error;      // "" on success; tag otherwise
            std::string message_id; // SDK- or caller-supplied id
        };

        // Plugin-initiated outbound on a paired session (Kind::SendText, 0x22).
        // Used by the alerts evaluator to ship pre-rendered alert envelopes to the peer
        // without waiting for the peer to poll. Blocks until the daemon emits a
        // SendTextAck or `timeout` elapses. The plugin MUST hold a binding on
        // `session_id`; the daemon returns SendTextResult{ok=false,
        // error="not_bound"} otherwise.
        //
        // `message_id`: pass the envelope's own message_id for log correlation,
        // or "" to mint a fresh 32-hex id.
        //
        // Returns immediately with error="connection_lost" if no connection is
        // currently established; the caller can retry later, or persist the
        // payload (alerts already do so via SQLite) and let a subsequent
        // reconnect drain it.
        // `expires_at` (unix seconds, 0 = daemon default) bounds how long the
        // relay holds this message. Agent-to-agent envelopes should always set it:
        // the daemon default is 2h, sized for an offline phone, but a reply whose
        // waiter has already timed out is relay garbage.
        SendTextResult send_text(
            const std::string &session_id,
            const std::string &text,
            std::string message_id = {},
            std::chrono::milliseconds timeout = std::chrono::seconds(30),
            std::uint64_t expires_at = 0);

    private:
        struct ConnectionState
        {
            int fd = -1;
            std::atomic<bool> alive{true};
        };

        struct SessionLane
        {
            struct Item
            {
                std::shared_ptr<ConnectionState> conn;
                agent::plugin::DeliverEvent deliver;
                std::shared_ptr<std::atomic<bool>> cancel;
            };

            // One entry per Deliver currently being processed by a lane worker.
            // Replaces the old single active_conn/active_message_id/active_cancel
            // triple — with Config::lane_workers > 1 several items can be
            // in flight on the same lane at once.
            struct Active
            {
                std::weak_ptr<ConnectionState> conn;
                std::shared_ptr<std::atomic<bool>> cancel;
            };

            explicit SessionLane(std::string id) : session_id(std::move(id)) {}

            std::string session_id;
            std::mutex mu;
            std::condition_variable cv;
            std::deque<Item> queue;
            std::unordered_map<std::string,
                               std::shared_ptr<std::atomic<bool>>>
                cancel_by_msg_id;
            std::unordered_map<std::string, Active> active_by_msg_id;
            bool stopping = false;
            std::atomic<bool> self_reaped{false};
            std::chrono::steady_clock::time_point last_activity =
                std::chrono::steady_clock::now();
            std::vector<std::thread> threads;
        };

        struct PendingReplyAck
        {
            bool done = false;
            bool ok = false;
            std::string error_message;
        };

        // Same shape as PendingReplyAck but distinct because the outcome
        // surface is different (delivered + error tag, not a single bool).
        struct PendingSendAck
        {
            bool done = false;
            bool delivered = false;
            std::string error;
        };

        void worker_loop();
        int connect_and_register();
        void run_session(std::shared_ptr<ConnectionState> conn);

        void dispatch_deliver(std::shared_ptr<ConnectionState> conn,
                              agent::plugin::DeliverEvent d);
        void process_deliver(std::shared_ptr<ConnectionState> conn,
                             const agent::plugin::DeliverEvent &d,
                             const std::shared_ptr<std::atomic<bool>> &cancel);

        bool send_frame(int fd, const agent::plugin::Frame &f);
        bool send_frame(const std::shared_ptr<ConnectionState> &conn,
                        const agent::plugin::Frame &f);
        void shutdown_connection(const std::shared_ptr<ConnectionState> &conn);
        void close_connection(const std::shared_ptr<ConnectionState> &conn);
        bool send_reply(const std::shared_ptr<ConnectionState> &conn,
                        const std::string &session_id,
                        const std::string &message_id,
                        const std::vector<std::uint8_t> &reply_wire,
                        std::uint64_t expires_at = 0);
        bool send_event(const std::shared_ptr<ConnectionState> &conn,
                        const AuditRecord &rec);
        // Live concurrent-dispatch depth on `session_id`'s lane (1 if serial or
        // the lane is gone). Read on the audit path to expose lane_workers > 1
        // parallelism on the dispatch audit line.
        std::size_t lane_inflight_for(const std::string &session_id);

        bool complete_reply_ack(std::uint64_t correlation_id,
                                bool ok,
                                std::string error_message = {});
        void fail_all_pending_reply_acks(std::string error_message);

        bool complete_send_ack(std::uint64_t correlation_id,
                               bool delivered,
                               std::string error);
        void fail_all_pending_send_acks(std::string error);

        bool wait_or_shutdown(std::chrono::milliseconds dur);
        std::chrono::milliseconds backoff_for(std::size_t attempt) const;
        std::uint64_t next_corr_id();

        void session_lane_loop(SessionLane *lane);
        std::size_t lane_worker_count() const;
        static void join_lane_threads(SessionLane &lane);
        void stop_session_lanes();
        void cancel_work_for_connection(const std::shared_ptr<ConnectionState> &conn);
        void cancel_in_flight(const std::string &session_id,
                              const std::string &message_id);
        void reap_idle_lanes_loop();

        Config cfg_;
        std::shared_ptr<CapabilityRouter> router_;
        PreLaneDeliverHook pre_lane_deliver_hook_;

        std::atomic<bool> started_{false};
        std::atomic<bool> running_{false};
        std::thread worker_;
        std::thread reaper_thread_;

        std::mutex shutdown_mu_;
        std::condition_variable shutdown_cv_;

        std::atomic<int> conn_fd_{-1};
        mutable std::mutex conn_mu_;
        std::shared_ptr<ConnectionState> current_conn_;

        std::mutex write_mu_;

        std::mutex reply_ack_mu_;
        std::condition_variable reply_ack_cv_;
        std::unordered_map<std::uint64_t, PendingReplyAck> pending_reply_acks_;

        // SendText/SendTextAck waiters. Separate map + cv from ReplyAck so the
        // two paths can't race on the same correlation id (they share a counter
        // but the ack maps are distinct).
        std::mutex send_ack_mu_;
        std::condition_variable send_ack_cv_;
        std::unordered_map<std::uint64_t, PendingSendAck> pending_send_acks_;

        std::mutex session_lanes_mu_;
        std::unordered_map<std::string,
                           std::shared_ptr<SessionLane>>
            session_lanes_;

        std::atomic<std::uint64_t> next_corr_id_{1};
        std::atomic<std::uint64_t> registrations_{0};
        std::atomic<std::uint64_t> heartbeats_sent_{0};
    };

} // namespace y_agent_receptacle
