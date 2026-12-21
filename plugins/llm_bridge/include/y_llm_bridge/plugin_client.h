// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PluginClient — the bridge's side of the Y Agent plugin protocol (v1).
//
// Responsibilities:
//   * Open a Unix-domain socket connection to yagentd-plugins.sock.
//   * Exchange a Register / RegisterAck handshake with the configured
//     plugin_id, plugin_token, and Skill descriptors.
//   * Emit Heartbeat frames every kHeartbeatInterval (15 s), matching
//     the daemon's watchdog window (60 s timeout).
//   * Read inbound Deliver frames and dispatch them to the matching Skill.
//   * Provide skills with a ReplyChannel that writes a single ReplyText
//     per Deliver (collect-then-reply — no streaming on v1).
//   * Reconnect with exponential backoff (1→2→4→8→16→60 s) on any
//     connection loss, re-registering all advertised skills automatically.
//   * Clean shutdown on stop(): sends a final Unregister with
//     reason="shutting_down" before closing the socket.
//
// Threading: a dedicated protocol thread owns the connect / read / heartbeat
// loop. Deliver frames are handed to per-session worker lanes, so all skills
// for the same session run serially on that session's lane while different
// sessions can run concurrently and the protocol thread keeps heartbeating.
//
// Lifetime: construct with a Config, register one or more Skills, then
// call start(). start() returns immediately; the worker thread runs
// until stop() is called (or the process exits). Destruction calls
// stop() if needed.
#pragma once

#include "agent/plugin_proto.h"
#include "y_llm_bridge/skill.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace y_llm_bridge
{
    class PluginClient
    {
    public:
        // Heartbeat cadence MUST be tighter than the daemon's watchdog timeout
        // (60 s; see plugin_server.h). 15 s gives us a 4x safety margin even
        // under transient stalls (system suspend, slow socket flush).
        static constexpr auto kHeartbeatInterval = std::chrono::seconds(15);

        // Maximum number of Deliver frames the bridge will queue per session
        // lane. Anything beyond this gets an immediate "too many pending
        // requests" ReplyText sent back, rather than silently accumulating in
        // memory while the upstream model is slow. Sized to match the daemon's
        // kMaxInFlightPerPlugin (8) — under normal operation the daemon's
        // own cap prevents the bridge from ever seeing this many, but this is
        // defense-in-depth against either (a) the daemon's cap being raised
        // or (b) a future SDK / wire-protocol revision that lifts it.
        static constexpr std::size_t kMaxPendingPerSessionLane = 8;

        // Reconnect backoff schedule, per the plan: 1s → 2s → 4s → 8s → 16s,
        // capped at 60s for all subsequent attempts. Each successful Register
        // (RegisterAck received) resets the counter back to the first slot.
        static constexpr std::chrono::seconds kReconnectBackoffs[] = {
            std::chrono::seconds(1),
            std::chrono::seconds(2),
            std::chrono::seconds(4),
            std::chrono::seconds(8),
            std::chrono::seconds(16),
        };
        static constexpr auto kReconnectBackoffMax = std::chrono::seconds(60);

        // How long to wait for the daemon's ack of a send. It may answer only
        // once the upload has ended, and one that stalls is moved to another
        // relay node after some 30 s, up to five nodes: giving up earlier would
        // take a message that still arrives for one that failed.
        static constexpr std::chrono::milliseconds kDaemonAckTimeout = std::chrono::seconds(180);

        struct Config
        {
            // Absolute path to yagentd-plugins.sock. If empty, default_socket()
            // is used (see source for platform-specific resolution).
            std::string socket_path;

            // plugin_id and plugin_token MUST match a plugins.json entry on
            // the daemon side. The token is the bridge's only authn factor.
            std::string plugin_id;
            std::string plugin_token;

            // Free-text identifiers echoed in Register. The daemon logs them
            // and surfaces them via `yagent plugin show`. No semantic effect.
            std::string sdk_name = "y-llm-bridge";
            std::string sdk_version = agent::plugin::kSdkVersion;

            // Plugin-side advertised capabilities. Defaults are fine.
            agent::plugin::PluginCapabilities capabilities;

            // Test hooks. Production builds leave these at their defaults.
            std::chrono::milliseconds heartbeat_interval =
                std::chrono::duration_cast<std::chrono::milliseconds>(kHeartbeatInterval);
            std::chrono::milliseconds register_timeout =
                std::chrono::seconds(5);
            // First reconnect delay; production uses the kReconnectBackoffs
            // table. Tests can dial this way down to make the reconnect loop
            // observable within milliseconds.
            std::chrono::milliseconds reconnect_initial =
                std::chrono::milliseconds(1000);
            // Upper bound for waiting on daemon ReplyAck after writing a
            // ReplyText. A timeout is treated as failed delivery so skills do
            // not commit assistant state for a reply the daemon never accepted.
            std::chrono::milliseconds reply_ack_timeout = kDaemonAckTimeout;

            // Analyst mode: when a Deliver arrives for a user-facing session
            // whose lane is already busy, acknowledge the daemon grant
            // immediately, queue the work inside the bridge, and deliver the
            // eventual answer with SendText. Sessions listed in the exclusion
            // set keep normal ReplyText grant semantics so tool replies release
            // their own daemon slots without being detached. Analyst main()
            // populates that set from analyst.vault_session_id.
            bool detach_queued_deliver_replies = false;
            std::vector<std::string> detached_reply_excluded_sessions;
        };

        explicit PluginClient(Config cfg);
        ~PluginClient();

        PluginClient(const PluginClient &) = delete;
        PluginClient &operator=(const PluginClient &) = delete;

        // Register a static Skill. MUST be called BEFORE start().
        void add_skill(std::shared_ptr<Skill> skill);

        // Mutate the runtime skill set after start(). The local dispatch maps are
        // updated atomically, then the full descriptor snapshot is published with
        // SkillUpdate when connected. If disconnected, the next Register carries
        // the new set. The return value reports whether the local set changed.
        bool add_skill_live(std::shared_ptr<Skill> skill);
        bool remove_skill_live(const std::string &name);

        // Deliver inspector hook. It can pass through, consume with an ack-only
        // ReplyText, or consume with exactly one text reply.
        //
        // Use case: the Analyst layer binds y-llm-bridge to both
        // the user session and the Analyst↔Vault session. The user session
        // routes Delivers to /agent as usual. The Vault session's Delivers
        // are Vault tool responses — the hook matches them to in-flight
        // tool calls and short-circuits.
        enum class DeliverDisposition
        {
            Pass,
            Ack,
            Reply
        };
        struct DeliverHookResult
        {
            DeliverDisposition disposition = DeliverDisposition::Pass;
            std::string reply_text;

            static DeliverHookResult pass() { return {}; }
            static DeliverHookResult ack()
            {
                return {DeliverDisposition::Ack, {}};
            }
            static DeliverHookResult reply(std::string text)
            {
                return {DeliverDisposition::Reply, std::move(text)};
            }
        };
        using DeliverHook = std::function<DeliverHookResult(
            const agent::plugin::DeliverEvent &d)>;
        void set_deliver_hook(DeliverHook hook);

        // Spawn the worker thread. Returns false if start() was already
        // called.
        bool start();

        // Signal the worker thread to shut down. Blocks until it has joined.
        // On the connected path, sends an Unregister(reason="shutting_down")
        // first so the daemon clears the plugin's skills promptly instead of
        // waiting for the heartbeat timeout. Idempotent.
        void stop();

        // True between start() and stop()/destructor. Note that this can be
        // true while not currently connected (i.e. the worker is in its
        // reconnect-sleep window).
        bool running() const { return running_.load(); }

        // Number of completed Register handshakes since start(). Mostly a
        // test affordance — proves reconnect actually re-registered, not just
        // re-opened the socket.
        std::uint64_t registrations() const { return registrations_.load(); }

        // Number of Heartbeats successfully written since start(). Lets tests
        // assert "we kept heartbeating under idle".
        std::uint64_t heartbeats_sent() const { return heartbeats_sent_.load(); }

        // Resolve the default plugin-socket path for the host. Same logic as
        // the daemon's agent::plugin::default_plugin_socket_path():
        //   $YAGENTD_PLUGIN_SOCKET if set
        //   macOS: $HOME/Library/Caches/com.ycomm.yagentd/yagentd-plugins.sock
        //   Linux: $XDG_RUNTIME_DIR/yagentd-plugins.sock
        //   else : /tmp/yagentd-plugins-<uid>.sock
        static std::string default_socket();

        // Outcome of send_text — exposes the daemon's SendTextAck verbatim so
        // callers can branch on the error tag (e.g. "not_bound" / "not_paired").
        // `message_id` is whatever the caller passed in (or the SDK-generated
        // id when the caller passed ""), echoed for log/correlation symmetry.
        struct SendTextResult
        {
            bool ok = false;        // true ⇔ daemon accepted relay upload
            std::string error;      // "" on success; tag otherwise
            std::string message_id; // SDK- or caller-supplied id
        };

        // Plugin-initiated outbound on a paired session. Blocks until the
        // daemon emits a SendTextAck or `timeout` elapses. The caller MUST hold a binding on
        // `session_id`; the daemon enforces this and returns
        // SendTextResult{ok=false,error="not_bound"} otherwise.
        //
        // `message_id`: callers shipping a y-agent/1 envelope should pass the
        // envelope's `message_id` here so daemon-side logs and the Vault's
        // eventual reply can be correlated. Pass "" to let the SDK mint a fresh
        // 32-hex id.
        //
        // Returns immediately with error="connection_lost" if no connection is
        // currently established.
        //
        // `suppress_push`: when true the daemon uploads the message to Y nodes
        // normally (the peer's app will poll and receive it) but does NOT fire
        // a push notification for it. Use when this SendText is the second
        // delivery of an event the user has already been pushed about — e.g.
        // the Analyst's forwarded rendered alert.
        // `image_b64` (+ `image_type`, defaulting to "png") rides inside the
        // encrypted body so the peer's app renders a chart inline — used by the
        // alert pump to ship a rendered PNG with a proactive alert. The
        // relay never sees it; it's part of the AES-GCM ciphertext.
        // `retry`: hand the message to the daemon, which keeps trying while no
        // relay node can be reached. For an answer nothing else sends again.
        SendTextResult send_text(
            const std::string &session_id,
            const std::string &text,
            std::string message_id = {},
            std::chrono::milliseconds timeout = kDaemonAckTimeout,
            bool suppress_push = false,
            const std::string &image_b64 = {},
            const std::string &image_type = {},
            std::uint64_t expires_at = 0,
            bool retry = false);

    private:
        struct ConnectionState;
        struct SessionLane;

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

        // Worker thread entry point — runs the connect/register/read loop until
        // running_ goes false.
        void worker_loop();

        // Single-attempt connect: opens the socket, sends Register, awaits
        // RegisterAck. Returns the connected fd on success, -1 on any failure
        // (timeout, refused, malformed ack). On success, registrations_ has
        // been incremented and the conn is ready for Heartbeat/Deliver traffic.
        int connect_and_register(std::uint64_t *registered_skills_generation);

        // Main per-connection loop. Reads frames, dispatches them, and emits
        // heartbeats at the configured cadence. Returns when the socket drops
        // (clean EOF, I/O error, oversize frame) or stop() is signaled.
        void run_session(std::shared_ptr<ConnectionState> conn);

        // Write one Frame to the socket under write_mu_. Returns false on any
        // I/O failure; callers should treat that as connection-lost.
        bool send_frame(int fd, const agent::plugin::Frame &f);
        bool send_frame(const std::shared_ptr<ConnectionState> &conn,
                        const agent::plugin::Frame &f);

        // Dispatch one Deliver frame to its registered Skill. Skills that
        // are not registered see a log message and an "unknown skill" reply
        // back to the peer.
        void dispatch_deliver(std::shared_ptr<ConnectionState> conn,
                              agent::plugin::DeliverEvent d);
        // `replied`, when non-null, is set to true the moment this turn emits
        // any text-bearing response to the peer. The lane loop's "still
        // working" watchdog reads it to decide whether the user has already
        // heard from us before the interstitial window elapses.
        void process_deliver(std::shared_ptr<ConnectionState> conn,
                             const agent::plugin::DeliverEvent &d,
                             bool detached_reply,
                             std::atomic<bool> *replied = nullptr);

        // Emit a single ReplyText. Bounded by kMaxMessageBytes; oversize
        // text is truncated with an "[output truncated]" suffix BEFORE being
        // sent, so the skill never sees a daemon-side PayloadTooLarge.
        bool send_reply(const std::shared_ptr<ConnectionState> &conn,
                        const agent::plugin::ReplyTextRequest &reply);
        bool send_reply_untracked(const std::shared_ptr<ConnectionState> &conn,
                                  const agent::plugin::ReplyTextRequest &reply);
        bool send_detached_reply(const agent::plugin::ReplyTextRequest &reply);
        bool should_detach_queued_reply(
            const agent::plugin::DeliverEvent &d) const;

        bool complete_reply_ack(std::uint64_t correlation_id,
                                bool ok,
                                std::string error_message = {});
        void fail_all_pending_reply_acks(std::string error_message);

        bool complete_send_ack(std::uint64_t correlation_id,
                               bool delivered,
                               std::string error);
        void fail_all_pending_send_acks(std::string error);

        // Build the skill descriptor list to ship in Register.
        std::vector<agent::plugin::Skill> skill_descriptors(
            std::uint64_t *generation = nullptr) const;
        bool send_skill_update(
            const std::shared_ptr<ConnectionState> &conn);
        bool handle_skill_update_conflict(std::uint64_t correlation_id,
                                          const std::string &message);

        // Wait up to `dur` for shutdown, returns true if shutdown was requested.
        bool wait_or_shutdown(std::chrono::milliseconds dur);

        // Pick the backoff delay for the n-th consecutive failed connect (1-indexed).
        std::chrono::milliseconds backoff_for(std::size_t attempt) const;

        Config cfg_;
        // Serialises mutation + publication so two full-list SkillUpdates cannot
        // overtake each other on the wire.
        std::mutex skill_update_mu_;
        mutable std::mutex skills_mu_;
        std::vector<std::shared_ptr<Skill>> skills_;
        std::unordered_map<std::string,
                           std::shared_ptr<Skill>>
            skills_by_name_;
        std::uint64_t skills_generation_ = 0;
        // SkillUpdate success is intentionally fire-and-forget, so retain only a
        // small rolling window of correlation ids. An Error{SkillNameConflict}
        // against one of these ids rolls the rejected name out of the local set.
        std::mutex skill_update_corr_mu_;
        std::deque<std::uint64_t> skill_update_corrs_;

        // Inspector hook (Analyst layer). Single hook, not a chain — only one
        // Analyst layer ever wires this; if that changes, compose hooks
        // externally before set_deliver_hook.
        DeliverHook deliver_hook_;

        std::atomic<bool> started_{false};
        std::atomic<bool> running_{false};
        std::thread worker_;

        std::mutex shutdown_mu_;
        std::condition_variable shutdown_cv_;

        // The connected fd is owned by the worker thread; stop() can shut it
        // down to unblock a pending read(). Stored as atomic int for cheap
        // CAS access; -1 means "no current connection".
        std::atomic<int> conn_fd_{-1};
        mutable std::mutex conn_mu_;
        std::shared_ptr<ConnectionState> current_conn_;

        // write_mu_ serialises send_frame() calls from the protocol thread
        // (heartbeats) and session lanes (replies).
        std::mutex write_mu_;

        std::mutex reply_ack_mu_;
        std::condition_variable reply_ack_cv_;
        std::unordered_map<std::uint64_t,
                           PendingReplyAck>
            pending_reply_acks_;

        // SendText/SendTextAck waiters. Separate map + cv from ReplyAck so the
        // two paths can't race on the same correlation id (they share a counter
        // but the ack maps are distinct).
        std::mutex send_ack_mu_;
        std::condition_variable send_ack_cv_;
        std::unordered_map<std::uint64_t,
                           PendingSendAck>
            pending_send_acks_;

        std::mutex session_lanes_mu_;
        std::unordered_map<std::string,
                           std::shared_ptr<SessionLane>>
            session_lanes_;
        // Idle-lane reaper. Periodically walks session_lanes_ and joins any
        // lane that has self-exited after kSessionLaneIdleTimeout of zero
        // traffic, preventing unbounded thread + map growth in long-running
        // daemons that see many distinct session_ids.
        std::thread reaper_thread_;
        static constexpr auto kSessionLaneIdleTimeout =
            std::chrono::minutes(5);
        static constexpr auto kSessionLaneReapInterval =
            std::chrono::seconds(60);

        // Correlation-id source. Plain incrementing counter; the daemon
        // doesn't use the id for anything other than echoing it back, so
        // uniqueness across reconnects is not required.
        std::atomic<std::uint64_t> next_corr_id_{1};

        std::atomic<std::uint64_t> registrations_{0};
        std::atomic<std::uint64_t> heartbeats_sent_{0};

        std::uint64_t next_corr_id();
        void stop_session_lanes();
        void session_lane_loop(SessionLane *lane);
        // Daemon socket dropped. Abort work associated with that connection so
        // an old in-flight LLM request does not keep consuming bridge slots
        // after the daemon has already reconnected and replayed the Deliver.
        void cancel_work_for_connection(const std::shared_ptr<ConnectionState> &conn);
        // Daemon sent DeliverCancel — flip the per-message cancel atomic so a
        // currently-running curl call aborts, and remove the entry from the
        // lane's queue if it hasn't started yet.
        void cancel_in_flight(const std::string &session_id,
                              const std::string &message_id);
        // Reaper-thread entry point — walks session_lanes_ every
        // kSessionLaneReapInterval and joins any lane whose loop exited via
        // idle timeout.
        void reap_idle_lanes_loop();
    };

} // namespace y_llm_bridge
