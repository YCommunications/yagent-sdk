// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// alerts — Vault-side watches + alert generation.
//
// Three concerns, three classes:
//
//   * AlertsStore     — SQLite-backed persistence for watches and the
//                       pending-alerts queue. Survives restart.
//   * AlertsHandler   — CapabilityHandler for `custom.watch`,
//                       `custom.unwatch`, `custom.watches`, `custom.alerts`.
//                       Approval gating for `custom.watch` is delegated to
//                       the receptacle's PolicyEngine via
//                       always_require_approval — the handler runs only
//                       AFTER the peer has consumed the confirm token, and
//                       additionally validates payload.confirm_token ==
//                       envelope.reply_to.
//   * AlertsEvaluator — background thread; ticks every N seconds, fetches
//                       a snapshot per unique symbol via the configured
//                       market MCP server, evaluates each active watch,
//                       and on a fire inserts an alert row + optionally
//                       calls the push hook.
//
// Push vs poll. The v1 plugin protocol has no plugin→peer unsolicited
// frame; ReplyText only correlates with an in-flight Deliver. So MVP
// supports two modes:
//   * Single-shot pull: Analyst calls `custom.alerts`, drain returns any
//     queued alerts immediately.
//   * Long-poll (recommended): Analyst calls `custom.alerts` with
//     `{wait_seconds: 1..60}`; the handler blocks until the next alert
//     for this session arrives or the deadline passes. AlertsStore's cv
//     wakes the wait the instant the evaluator inserts an alert, so
//     end-to-end latency is bounded by the evaluator's tick, not the
//     poll cadence.
// The PushSender hook is retained for a future daemon-side OutboundText
// Kind which would deliver alerts truly unsolicited (no Analyst poll).
#pragma once

#include "y_agent_receptacle/capability_handler.h"
#include "y_agent_receptacle/config.h"
#include "y_agent_receptacle/mcp_handler.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace y_agent_receptacle
{
    // One persisted watch.
    struct Watch
    {
        std::string watch_id; // ULID-style 26-char id
        std::string session_id;
        std::string notify_session_id; // phone/user session for alert forwarding
        std::string peer_device_hash;
        std::string symbol;
        std::string kind;        // "price_breaks" | "price_delta" | "volatility_spike" | "news_event"
        std::string params_json; // condition-specific JSON (validated on insert)
        std::int64_t created_at_unix = 0;
        std::int64_t expires_at_unix = 0;
        std::int64_t last_check_unix = 0;
        std::int64_t last_fire_unix = 0;
        std::string last_value_json; // stateful state (e.g. last price for delta math)
    };

    // One fired alert awaiting delivery.
    struct PendingAlert
    {
        std::int64_t alert_id = 0; // SQLite rowid
        std::string watch_id;
        std::string session_id;
        std::int64_t fired_at_unix = 0;
        std::string payload_json; // ready-to-ship y-agent/1 payload body
    };

    // ---------------------------------------------------------------------------
    // AlertsStore — SQLite wrapper. Single-threaded by design: all calls go
    // through one connection guarded by the store's mutex. The evaluator
    // thread and the handler thread share the same store.
    // ---------------------------------------------------------------------------
    class AlertsStore
    {
    public:
        AlertsStore();
        ~AlertsStore();

        AlertsStore(const AlertsStore &) = delete;
        AlertsStore &operator=(const AlertsStore &) = delete;

        // Open + migrate the schema. db_path "" ⇒ in-memory (for tests). On
        // failure returns false and *err carries a human diagnostic.
        bool open(const std::string &db_path, std::string *err = nullptr);
        void close();

        // Insert. The store generates and returns a fresh watch_id.
        std::optional<std::string>
        insert_watch(const Watch &w, std::string *err = nullptr);

        bool delete_watch(const std::string &watch_id,
                          const std::string &session_id,
                          std::string *err = nullptr);

        std::vector<Watch> list_watches_for_session(const std::string &session_id) const;
        std::vector<Watch> list_all_active() const;
        std::size_t count_active_for_session(const std::string &session_id) const;

        // Mark a watch as just-evaluated; updates last_check_unix and
        // optionally last_value_json. Used by the evaluator after every tick.
        bool record_check(const std::string &watch_id,
                          std::int64_t now_unix,
                          const std::string *last_value_json = nullptr);

        // Insert a fired alert. The store stamps fired_at_unix and assigns
        // the rowid. Also bumps the watch's last_fire_unix.
        std::optional<std::int64_t>
        insert_alert(const std::string &watch_id,
                     const std::string &session_id,
                     std::int64_t fired_at_unix,
                     const std::string &payload_json,
                     std::string *err = nullptr);

        // Drain undelivered alerts for a session. After return, every alert
        // returned has delivered_at_unix set to now_unix.
        std::vector<PendingAlert>
        drain_undelivered(const std::string &session_id, std::int64_t now_unix);

        // GC: delete watches with expires_at_unix < now and their alerts.
        std::size_t purge_expired(std::int64_t now_unix);

        // Long-poll support. `has_undelivered` is a cheap COUNT(*) query;
        // `wait_for_undelivered` blocks until an alert for `session_id` exists,
        // `deadline` passes, or `cancel` trips. Returns true iff an alert exists
        // at return time. The 1-second internal poll catches `cancel` flips
        // (which don't notify the cv).
        bool has_undelivered(const std::string &session_id) const;
        bool wait_for_undelivered(
            const std::string &session_id,
            std::chrono::steady_clock::time_point deadline,
            const std::shared_ptr<std::atomic<bool>> &cancel);

        // Wake every long-poll waiter (used on shutdown to drain blocked threads).
        void notify_all_waiters();

    private:
        bool exec(const char *sql, std::string *err);
        bool prepare(const char *sql, sqlite3_stmt **stmt, std::string *err);

        mutable std::mutex mu_;
        sqlite3 *db_ = nullptr;

        // Long-poll wakeup. Independent mutex so insert_alert (under mu_)
        // doesn't have to also hold cv_mu_; we notify after releasing mu_.
        mutable std::mutex cv_mu_;
        std::condition_variable cv_;
    };

    // ---------------------------------------------------------------------------
    // AlertsHandler — four capability classes share one store. Constructed
    // together via build_alerts_handlers() so the wiring lives in one place.
    // ---------------------------------------------------------------------------

    // Callback type for outbound push. session_id + payload_bytes → success.
    // MVP receptacle wires this to a no-op returning false; a future daemon
    // change would route this to a SendText-style frame.
    using PushSender = std::function<bool(const std::string &session_id,
                                          const std::vector<std::uint8_t> &payload_bytes)>;

    // custom.watch — register a watch. Approval gating is enforced by the
    // receptacle's PolicyEngine before handle() is ever called; the handler
    // then additionally verifies payload.confirm_token == envelope.reply_to
    // so the schema requirement is honored.
    class WatchRegisterHandler final : public CapabilityHandler
    {
    public:
        WatchRegisterHandler(std::shared_ptr<AlertsStore> store,
                             AlertsConfig cfg);
        std::string capability() const override { return "custom.watch"; }
        std::string description() const override
        {
            return "Register a Vault-side watch on a symbol. Requires approval.";
        }
        CapabilityResult handle(const Envelope &env, const CallContext &ctx) override;

    private:
        std::shared_ptr<AlertsStore> store_;
        AlertsConfig cfg_;
    };

    class WatchUnregisterHandler final : public CapabilityHandler
    {
    public:
        explicit WatchUnregisterHandler(std::shared_ptr<AlertsStore> store)
            : store_(std::move(store)) {}
        std::string capability() const override { return "custom.unwatch"; }
        std::string description() const override
        {
            return "Remove a previously-registered watch by id.";
        }
        CapabilityResult handle(const Envelope &env, const CallContext &ctx) override;

    private:
        std::shared_ptr<AlertsStore> store_;
    };

    class WatchListHandler final : public CapabilityHandler
    {
    public:
        explicit WatchListHandler(std::shared_ptr<AlertsStore> store)
            : store_(std::move(store)) {}
        std::string capability() const override { return "custom.watches"; }
        std::string description() const override
        {
            return "List the watches registered by this session.";
        }
        CapabilityResult handle(const Envelope &env, const CallContext &ctx) override;

    private:
        std::shared_ptr<AlertsStore> store_;
    };

    // custom.alerts — drain pending alerts. Supports an optional `wait_seconds`
    // long-poll so the Analyst gets near-real-time push without needing a new
    // daemon Kind; the evaluator wakes the wait via the store's cv.
    class AlertsDrainHandler final : public CapabilityHandler
    {
    public:
        explicit AlertsDrainHandler(std::shared_ptr<AlertsStore> store)
            : store_(std::move(store)) {}
        std::string capability() const override { return "custom.alerts"; }
        std::string description() const override
        {
            return "Drain pending alerts for this session; optional wait_seconds "
                   "long-polls until the next alert or timeout.";
        }
        CapabilityResult handle(const Envelope &env, const CallContext &ctx) override;

    private:
        std::shared_ptr<AlertsStore> store_;
    };

    // ---------------------------------------------------------------------------
    // AlertsEvaluator — background ticker.
    // ---------------------------------------------------------------------------
    class AlertsEvaluator
    {
    public:
        AlertsEvaluator(std::shared_ptr<AlertsStore> store,
                        std::shared_ptr<McpServerManager> mcp_mgr,
                        AlertsConfig cfg,
                        PushSender push = nullptr);
        ~AlertsEvaluator();

        AlertsEvaluator(const AlertsEvaluator &) = delete;
        AlertsEvaluator &operator=(const AlertsEvaluator &) = delete;

        void start();
        void stop();

        // Install / replace the push hook. MUST be called before start();
        // calling after start() is a programming error (the loop thread
        // reads push_ without a lock). Used by main.cpp to wire the
        // PluginClient::send_text path after the bundle is built but before
        // the evaluator begins ticking.
        void set_push(PushSender push) { push_ = std::move(push); }

        // Test affordance: run one evaluation pass synchronously and return
        // how many alerts fired. Returns 0 if no watches were active.
        std::size_t tick_once();

    private:
        void loop();

        std::shared_ptr<AlertsStore> store_;
        std::shared_ptr<McpServerManager> mcp_mgr_;
        AlertsConfig cfg_;
        PushSender push_;

        std::atomic<bool> running_{false};
        std::thread thread_;
        std::mutex shutdown_mu_;
        std::condition_variable shutdown_cv_;
    };

    // Build the four handlers + evaluator with a shared store. Returns nullptr
    // on failure (e.g. cannot open SQLite). *err set on failure.
    struct AlertsBundle
    {
        std::shared_ptr<AlertsStore> store;
        std::shared_ptr<WatchRegisterHandler> watch_register;
        std::shared_ptr<WatchUnregisterHandler> watch_unregister;
        std::shared_ptr<WatchListHandler> watch_list;
        std::shared_ptr<AlertsDrainHandler> alerts_drain;
        std::unique_ptr<AlertsEvaluator> evaluator;
    };

    std::optional<AlertsBundle>
    build_alerts_bundle(const AlertsConfig &cfg,
                        std::shared_ptr<McpServerManager> mcp_mgr,
                        PushSender push,
                        std::string *err = nullptr);

} // namespace y_agent_receptacle
