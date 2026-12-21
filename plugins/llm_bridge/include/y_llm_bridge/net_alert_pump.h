// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// NetAlertPump — the Analyst's proactive alert loop.
//
// The MCP server is the deterministic authority: its collector detects anomalies and
// its alert gate (Python, dedupe/hysteresis/cooldown) decides which findings
// are alert-worthy. This background task is the LLM side of "the LLM generates
// the alert": it long-polls `net_wait_alert`, asks the Analyst to narrate each
// fired finding in plain language, optionally renders a relevant chart via
// `net_chart`, and pushes the result to every configured operator Y session
// with PluginClient::send_text (the same outbound path the Analyst already
// uses). Narration and chart rendering happen once per finding; delivery is
// one send_text per session, so the daemon encrypts each copy with that
// session's own key and posts it to that session's own derived address.
//
//   server.net_wait_alert ──blocks── finding ─┐
//                                               ▼
//        LlmClient narrates ──▶ send_text(session_1, +image)
//                           └─▶ send_text(session_2, +image) … per recipient
//
// IMPORTANT: the pump owns a DEDICATED McpClient, separate from the one backing
// the /agent net_* tools. net_wait_alert blocks for up to its timeout, and
// McpClient serialises one in-flight RPC behind call_mu_ — sharing a client
// would stall a user's net_status behind the long-poll. Two clients = two
// independent MCP sessions, so the poll never blocks interactive tool calls.
//
// Single-message-per-alert guarantee: the worker is one thread and narrates
// each finding synchronously, so alerts are processed strictly one at a time
// (the server's finding table is the durable queue for any backlog — the next
// finding arrives on the following net_wait_alert poll). Each narration runs
// with ChatCompletionRequest::exclusive set, so it drains any in-flight chat
// generation and blocks new ones until it finishes — a user message landing on
// a chat skill can never interleave with and truncate an alert mid-stream. And
// a narration that still comes back empty/truncated falls back to the
// deterministic finding summary rather than shipping a half-written fragment.
//
// Critical-alert analysis (network monitoring): once a CRITICAL finding has been
// delivered, the pump queues a background analysis — `net_analyze` gathers the
// evidence (the node's alert history, the last hours of related telemetry,
// fleet context), the model explains it, and the result goes to the same
// recipients as a SECOND message. The alert is never held back for it: jobs
// are queued only after the whole batch has been sent, run on their own worker
// thread, and each is bounded by `analysis_timeout_seconds` (15 min) from
// delivery. When the model is unavailable or the deadline passes, the
// deterministic `highlights` from the evidence are sent instead. An analysis
// the operator asks for (→ net_analyze) never goes through here and is
// never bounded by that deadline.
//
// Lifetime: construct, then start() (spawns the poll thread and the analysis
// worker). stop() signals both and joins; it's safe to call stop() without
// start(). The destructor calls stop(). The pump tolerates an MCP server that is
// down or restarts — it re-handshakes its McpClient and backs off rather than
// spinning.
#pragma once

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
#include <vector>

namespace y_llm_bridge
{
    class McpClient;
    class LlmClient;
    class PluginClient;

    class NetAlertPump
    {
    public:
        struct Config
        {
            // Operator sessions that receive proactive alerts. Each alert is
            // narrated once, then sent to every session with its own SendText —
            // the daemon encrypts each copy with that session's key and posts it
            // to that session's derived address. Empty → the pump starts but
            // idles (no net_wait_alert polls, so findings stay queued server-side)
            // until set_session_ids()/add_session() supplies a recipient.
            std::vector<std::string> session_ids;
            // MCP long-poll tool. Kept configurable so non-network providers can
            // expose their own queue (for example news_wait_alert).
            std::string wait_tool_name = "net_wait_alert";
            // Non-empty enables durable lease/ack arguments supported by y-news.
            std::string ack_tool_name;
            std::string consumer_id;
            // The server's name in the pump's EVT markers when the server's own
            // name is not a plain token (letters, digits, '-', '_') — the name
            // `EVT mcp_up` gives it, so findings and alerts land on that node.
            // McpSkillManager sets it; "" → "netmcp".
            std::string event_name;
            // System prompt for narration. Empty → a sensible built-in persona:
            // the network monitor, or a news narrator when wait_tool_name is a news_* tool.
            std::string persona;
            // net_wait_alert long-poll deadline (server clamps to 1..60).
            int wait_timeout_seconds = 30;
            // Per-MCP-call transport deadline. Must exceed wait_timeout_seconds so
            // the long-poll isn't cut off by the transport timeout.
            int call_timeout_seconds = 45;
            // Only narrate findings at/above this severity ("" = all). Forwarded to
            // net_wait_alert so the server does the filtering.
            std::string severity_min;
            // Render and attach a net_chart PNG for findings that have a natural
            // chart (traffic/load, churn). Recovery/info notices never get one.
            bool attach_charts = true;
            // Hard cap on findings narrated per wake, so a burst can't flood the
            // operator in one batch.
            int max_alerts_per_wake = 5;
            // Backoff after a transport failure before re-polling (also the
            // re-handshake cadence when the server is down).
            int reconnect_backoff_seconds = 5;
            // Per-narration token budget — alerts are 1-2 sentences.
            int narration_max_tokens = 160;

            // ---- Critical-alert analysis (see the file comment) --------------
            // Evidence tool; "" disables analysis (news queues, or a server
            // that predates the tool). McpSkillManager sets it on discovery.
            std::string analysis_tool_name;
            // Deadline per alert-triggered analysis, counted from delivery of the
            // alert (queue wait included).
            int analysis_timeout_seconds = 15 * 60;
            // Hours of telemetry the evidence covers; alert history is always the
            // node's whole retained record.
            int analysis_hours = 10;
            int analysis_max_tokens = 700;
            // The gate re-fires a standing condition as a reminder (5 m, 15 m,
            // 35 m, …); the same node + alert type is not re-analysed within
            // this window, so reminders do not each trigger a new analysis.
            int analysis_repeat_seconds = 3600;
            // System prompt for the analysis ("" → built-in).
            std::string analysis_persona;
        };

        NetAlertPump(std::shared_ptr<McpClient> mcp,
                     std::shared_ptr<LlmClient> llm,
                     std::shared_ptr<PluginClient> plugin,
                     Config cfg);
        ~NetAlertPump();

        NetAlertPump(const NetAlertPump &) = delete;
        NetAlertPump &operator=(const NetAlertPump &) = delete;

        // Spawn the worker thread. Returns false (and logs) if a dependency is
        // null or start() was already called. An empty session list is fine —
        // the pump idles until one is supplied at runtime.
        bool start();

        // Signal the worker to stop and join it. Idempotent; safe without start().
        void stop();

        bool running() const { return running_.load(); }

        // True for a delivered finding that gets an automatic analysis: severity
        // critical, and not a recovery notice.
        static bool wants_analysis(const std::string &finding_json);

        // The citation appended to a narrated news alert — article title, source,
        // publication date and time, link — or "" for a finding with no link (every
        // network finding). Deterministic; public as a test seam.
        static std::string news_citation(const std::string &finding_json);

        // Build the follow-up analysis message for one delivered finding:
        // evidence via analysis_tool_name, then the model, bounded by
        // `deadline`; falls back to the evidence highlights. Never empty.
        // Blocking — the analysis worker calls it; public as a test seam.
        std::string analyze_finding(const std::string &finding_json,
                                    std::chrono::steady_clock::time_point deadline);

        // The narration system prompt actually in force: the configured one, or
        // the built-in the constructor picked for this queue. Inspection
        // affordance — the built-ins carry contract-bearing clauses (an incident
        // must not be narrated as a single-node event) that are worth pinning.
        const std::string &persona() const { return cfg_.persona; }

        // ---- Runtime recipient management (thread-safe) ----------------------
        // The `alert_sessions` agent tool drives these so the operator can change
        // recipients from a Y conversation without editing config or restarting.
        // Mutations wake an idling worker immediately. add/remove return false
        // when the id was already present / not found.
        std::vector<std::string> session_ids() const;
        const std::vector<std::string> &configured_session_ids() const
        {
            return cfg_.session_ids;
        }
        void set_session_ids(std::vector<std::string> ids);
        bool add_session(const std::string &session_id);
        bool remove_session(const std::string &session_id);

        // Deterministic routing seam: broadcasts return every configured session;
        // targeted findings return only their owner (or empty if unsubscribed).
        static std::vector<std::string> recipients_for_target(
            const std::vector<std::string> &configured,
            const std::string &target_session);

        // Routing seam for providers that resolve recipients themselves: a server that
        // applies each session's alert-type subscription (net_alert_prefs) at lease
        // time and returns the eligible sessions as the finding's
        // `recipient_session_ids`. Intersects that with the list we currently hold
        // (in configured order); empty means nobody wants this alert — skip it.
        static std::vector<std::string> subscribed_recipients(
            const std::vector<std::string> &configured,
            const std::vector<std::string> &subscribed);

    private:
        void loop();
        // One wake: long-poll once, narrate + send each fired finding. Returns
        // false on a transport failure so the caller backs off (and re-handshakes).
        bool poll_once();
        // Narrate one finding into a short operator-facing message. Falls back to
        // the finding's own summary if the model is unreachable/empty.
        std::string narrate(const std::string &finding_json,
                            const std::string &fallback_summary);
        // Fetch a chart PNG (base64) for kind/window/metric; "" on any failure.
        // (chart selection — kind/window/metric from a finding — is a file-local
        // helper in the .cpp so the header stays free of the JSON type.)
        std::string fetch_chart(const std::string &kind, const std::string &window,
                                const std::string &metric, std::string *image_type);
        // Sleep up to `secs`, returning early if stop() was signalled.
        void wait_or_stop(int secs);
        // Idle wait while there are no recipients: returns early on stop() or as
        // soon as a session is added.
        void wait_for_sessions(int secs);

        struct AnalysisJob
        {
            std::string finding_json;
            std::vector<std::string> recipients; // sessions the alert reached
            std::chrono::steady_clock::time_point deadline;
        };
        // Queue analyses for a sent batch (dedupe + bound applied here).
        void queue_analyses(std::vector<AnalysisJob> jobs);
        void analysis_loop();
        // Poll-thread watchdog: abort a running analysis past its deadline (a
        // generation still waiting for a model slot is not covered by the
        // transfer timeout).
        void enforce_analysis_deadline();

        std::shared_ptr<McpClient> mcp_;
        std::shared_ptr<LlmClient> llm_;
        std::shared_ptr<PluginClient> plugin_;
        Config cfg_;

        // Recipient list, mutable at runtime via the accessors above. Guarded by
        // its own mutex (not wake_mu_) so a slow poll never blocks a tool call
        // that just wants to read or edit the list. cfg_.session_ids seeds it in
        // the constructor and is not consulted afterwards.
        mutable std::mutex sessions_mu_;
        std::vector<std::string> sessions_;

        std::atomic<bool> started_{false};
        std::atomic<bool> running_{false};
        std::atomic<std::uint64_t> alerts_sent_{0};
        std::thread worker_;
        std::mutex wake_mu_;
        std::condition_variable wake_cv_;

        std::thread analysis_worker_;
        std::mutex analysis_mu_; // guards analysis_queue_ + analysed_at_
        std::condition_variable analysis_cv_;
        std::deque<AnalysisJob> analysis_queue_;
        // "node|detector" → when it was last queued, for analysis_repeat_seconds.
        std::unordered_map<std::string, std::chrono::steady_clock::time_point>
            analysed_at_;
        // The worker's g_dispatch_cancel_token: stop() and the deadline watchdog
        // set it to abort an in-flight generation.
        std::atomic<bool> analysis_cancel_{false};
        // Deadline of the running job (steady_clock ms since epoch), 0 = idle.
        std::atomic<std::int64_t> analysis_deadline_ms_{0};
        std::atomic<std::uint64_t> analyses_sent_{0};
    };
} // namespace y_llm_bridge
