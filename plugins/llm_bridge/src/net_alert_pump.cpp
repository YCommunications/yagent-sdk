// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// NetAlertPump — see include/y_llm_bridge/net_alert_pump.h for the contract.
#include "y_llm_bridge/net_alert_pump.h"

#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/log_line.h"
#include "y_llm_bridge/mcp_client.h"
#include "y_llm_bridge/plugin_client.h"
#include "y_llm_bridge/utf8.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <iostream>
#include <utility>

namespace y_llm_bridge
{
    using json = nlohmann::json;

    namespace
    {
        // The server's name in EVT markers. McpSkillManager prints `EVT mcp_up
        // name=` with the server's own name when that is a plain token and its
        // name_hint otherwise; this follows the same rule (re-read on every use,
        // so a renamed server is followed), with `fallback` — the manager's
        // name — in place of the hint. A raw name with a space in it would split
        // the line's key=value fields.
        std::string marker_name(const std::string &discovered,
                                const std::string &fallback)
        {
            const bool plain =
                !discovered.empty() &&
                std::all_of(discovered.begin(), discovered.end(),
                            [](unsigned char ch)
                            { return std::isalnum(ch) || ch == '-' || ch == '_'; });
            if (plain)
                return discovered;
            return fallback.empty() ? std::string("netmcp") : fallback;
        }

        // The finding handed to this persona may be a single alert OR a coalesced
        // incident (the server merges correlated alerts at lease time). The
        // incident clause is not decoration: without it a
        // 20-alert fleet outage is narrated as whichever single node happens to be the
        // incident's primary member, silently discarding the breadth the coalescing
        // exists to compute.
        constexpr const char *kDefaultPersona =
            "You are the operator's Y Network monitor. You are handed "
            "ONE deterministic monitoring finding (JSON) that has already fired through "
            "dedupe/cooldown — it is ground truth. Write a single concise alert for the "
            "operator: 1-2 sentences, plain language, lead with what happened and the "
            "node/metric, then the number that triggered it. "
            "If the finding has an `incident` object it is ONE event that tripped "
            "several alerts at once, NOT a single node: your first sentence must give "
            "the scope — `incident.size` correlated alerts across the nodes listed in "
            "`incident.nodes` (say how many nodes when there is more than one) and the "
            "detectors in `incident.detectors` — and only then the primary detail. "
            "Never describe an incident as affecting one node when `incident.nodes` "
            "lists more, and never claim a count the `incident` block does not state. "
            "No preamble, no markdown "
            "headers, no questions, do not invent any numbers beyond the finding.";

        // Default persona when the pump drives a news-alert queue (news_wait_alert):
        // the finding is a gated news story, not a node/metric anomaly. The article
        // link/title/source are appended deterministically after narration (see
        // citation_for), so the model is told to leave them out.
        constexpr const char *kDefaultNewsPersona =
            "You are the operator's news watch. You are handed ONE news-story finding "
            "(JSON) that has already passed the alert gate — it is ground truth. Write "
            "a single concise alert for the operator: 1-2 sentences, plain language, "
            "summarizing what happened from the finding's summary and headline; name "
            "the matched subject when one is present. "
            // y-news carries feeds in nine languages, and the finding's citation block
            // keeps the article's ORIGINAL-language title. Handed that, a small model
            // drifts into the source language and the operator gets a German or French
            // alert. The rule is stated as its own imperative for that reason.
            "ALWAYS WRITE THE ALERT IN ENGLISH, even when the finding's summary, "
            "headline or article title is in German, French, Spanish, Russian or any "
            "other language — translate it rather than repeating the source wording. "
            "No preamble, no markdown "
            "headers, no questions, no URLs (the article link is appended separately), "
            "and do not invent any facts beyond the finding.";

        // Pull the JSON-RPC `result` out of a CallResult, preferring the structured
        // dict the Python mcp SDK returns under `structuredContent`. Returns false if
        // the call failed at the wire level or the body wasn't a usable JSON-RPC result.
        bool result_struct(const McpClient::CallResult &cr, json *out)
        {
            if (!cr.ok)
                return false;
            json resp = json::parse(cr.response_json, nullptr, /*allow_exceptions=*/false);
            if (resp.is_discarded() || !resp.is_object())
                return false;
            if (resp.contains("error") && resp["error"].is_object())
                return false;
            if (!resp.contains("result") || !resp["result"].is_object())
                return false;
            const json &result = resp["result"];
            if (result.contains("structuredContent") &&
                result["structuredContent"].is_object())
            {
                *out = result["structuredContent"];
                return true;
            }
            // Fall back to a JSON-decoded text content block.
            if (result.contains("content") && result["content"].is_array())
            {
                for (const auto &block : result["content"])
                {
                    if (block.is_object() && block.value("type", "") == "text" &&
                        block.contains("text") && block["text"].is_string())
                    {
                        json parsed = json::parse(block["text"].get<std::string>(),
                                                  nullptr, /*allow_exceptions=*/false);
                        if (!parsed.is_discarded() && parsed.is_object())
                        {
                            *out = std::move(parsed);
                            return true;
                        }
                    }
                }
            }
            return false;
        }

        // Leading status icon for an operator alert: 🛑 critical, ⚠️ warning, ✅ recovery,
        // ℹ️ info. A recovery notice is an `info` finding whose summary reports recovery.
        std::string severity_icon(const std::string &severity, const std::string &summary)
        {
            if (severity == "critical")
                return "🛑";
            if (severity == "warning")
                return "⚠️";
            if (severity == "info" && summary.find("recovered") != std::string::npos)
                return "✅";
            return "ℹ️";
        }

        // A string field that may be absent or JSON null (Python's None) — never throw.
        std::string str_field(const json &obj, const char *key)
        {
            if (obj.is_object() && obj.contains(key) && obj[key].is_string())
                return obj[key].get<std::string>();
            return "";
        }

        // A string array field that may be absent, null, or hold non-strings.
        std::vector<std::string> str_array_field(const json &obj, const char *key)
        {
            std::vector<std::string> out;
            if (!obj.is_object() || !obj.contains(key) || !obj[key].is_array())
                return out;
            for (const auto &e : obj[key])
                if (e.is_string())
                    out.push_back(e.get<std::string>());
            return out;
        }

        // Deterministic article citation for a news finding: the exact title, source
        // name, publication date and time, and link from the finding's `article`
        // {title, source, url, published_at} (bare `url` as a fallback). Appended
        // after narration precisely because an LLM cannot be trusted to reproduce
        // titles, dates or URLs verbatim. `published_at` arrives preformatted
        // ("2026-11-18 06:05 PST", or a bare date when the feed gave no time).
        // Network findings carry none of these, so this returns "" and leaves
        // network alerts untouched.
        std::string citation_for(const json &f)
        {
            json article = json::object();
            if (f.contains("article") && f["article"].is_object())
                article = f["article"];
            std::string url = str_field(article, "url");
            if (url.empty())
                url = str_field(f, "url");
            if (url.empty())
                return "";
            const std::string title = str_field(article, "title");
            const std::string source = str_field(article, "source");
            const std::string published = str_field(article, "published_at");
            std::string out = "\n";
            if (!title.empty())
            {
                out += "📰 " + title;
                if (!source.empty())
                    out += " — " + source;
                out += "\n";
            }
            if (!published.empty())
                out += "🕒 " + published + "\n";
            out += url;
            return out;
        }

        // Read `predictive` robustly: it arrives from the finding table as an int (0/1),
        // not a JSON bool, so bool-only accessors would throw/miss it.
        bool finding_is_predictive(const json &f)
        {
            if (!f.contains("predictive"))
                return false;
            const json &p = f["predictive"];
            if (p.is_boolean())
                return p.get<bool>();
            if (p.is_number())
                return p.get<long long>() != 0;
            return false;
        }

        // Window spanning a predictive finding's lead time (now → eta_unix): the further
        // out the predicted crossing, the more history the forecast chart shows.
        std::string extended_window(const json &f)
        {
            if (f.contains("eta_unix") && f["eta_unix"].is_number() &&
                f.contains("ts") && f["ts"].is_number())
            {
                const long long lead =
                    f["eta_unix"].get<long long>() - f["ts"].get<long long>();
                if (lead > 0)
                {
                    if (lead <= 12LL * 3600)
                        return "day";
                    if (lead <= 7LL * 86400)
                        return "week";
                    return "month";
                }
            }
            return "day";
        }

        // Choose the chart to attach for a finding — kind/window/metric — or false when
        // the detector has no single illuminating chart. Observed anomalies get a
        // last-hour chart of the here-and-now; a predictive finding is about an extended
        // horizon, so it gets a forecast chart windowed to that lead time instead.
        bool chart_spec_for(const json &f, std::string *kind, std::string *window,
                            std::string *metric)
        {
            *metric = f.value("metric", ""); // "" → net_chart plots its default series
            if (finding_is_predictive(f))
            {
                *kind = "forecast";
                *window = extended_window(f);
                return true;
            }
            const std::string detector = f.value("detector", "");
            if (detector == "traffic_anomaly")
            {
                *kind = "load";
                *window = "hour";
                return true;
            }
            if (detector == "directory_churn")
            {
                *kind = "distribution";
                *window = "hour";
                return true;
            }
            // rtt_spike / clock_desync / reputation_decay / availability_flap /
            // node_unreachable have no single illuminating network chart — skip.
            return false;
        }

        // Default persona for the follow-up analysis of a critical alert. The
        // evidence's `questions` field is what makes the analysis depend on the
        // alert type — the monitoring server owns that per-detector knowledge.
        constexpr const char *kDefaultAnalysisPersona =
            "You are the Y Network monitor's incident analyst. You are handed ONE critical "
            "monitoring alert (JSON, already sent to the operator — ground truth) "
            "and an evidence pack from net_analyze (JSON, deterministic): the "
            "affected node(s)' alert history over the whole retained record, the "
            "last hours of telemetry related to this alert type (availability, "
            "outages, restarts, hourly trend, how peers see the node), and fleet "
            "context (other alerting nodes, least-available nodes, the monitor's "
            "own health). Answer the evidence's `questions` in plain text for the "
            "operator, at most 8 short lines, no markdown headers:\n"
            "Likely cause: the most probable explanation the evidence supports, and "
            "how sure you are.\n"
            "History: whether this node/condition happened before (counts, when) — "
            "a recurring, unstable node or a first occurrence.\n"
            "Evidence: the 2-4 figures that support the cause.\n"
            "Next check: one concrete thing to verify.\n"
            "Use only numbers present in the evidence (`highlights` are already "
            "correct sentences), quote times from `_utc` fields as HH:MM UTC, and "
            "if the evidence cannot establish a cause, say so instead of guessing. "
            "If network.monitor shows collecting=false or ok_rate near 0, say the "
            "monitor itself may be blind before blaming the network. ALWAYS WRITE "
            "IN ENGLISH.";

        constexpr std::size_t kMaxQueuedAnalyses = 4;
        constexpr std::size_t kAnalysisTitleMaxBytes = 160;
        constexpr std::size_t kAnalysisMaxNodes = 4;

        std::chrono::milliseconds remaining(std::chrono::steady_clock::time_point deadline)
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
        }

        std::string trim(const std::string &text)
        {
            const auto a = text.find_first_not_of(" \t\r\n");
            if (a == std::string::npos)
                return "";
            const auto b = text.find_last_not_of(" \t\r\n");
            return text.substr(a, b - a + 1);
        }

        // Every `<key>` that has a rendered `<key>_utc` sibling is dropped: the
        // model is told to quote the UTC strings, and the raw epochs only cost
        // tokens and invite in-head date arithmetic.
        json without_raw_timestamps(const json &v)
        {
            if (v.is_array())
            {
                json out = json::array();
                for (const auto &e : v)
                    out.push_back(without_raw_timestamps(e));
                return out;
            }
            if (!v.is_object())
                return v;
            json out = json::object();
            for (auto it = v.begin(); it != v.end(); ++it)
            {
                if (v.contains(it.key() + "_utc"))
                    continue;
                out[it.key()] = without_raw_timestamps(it.value());
            }
            return out;
        }

        // The nodes an analysis is about: an incident's node list, else the
        // finding's own node. "network" (directory alerts) is left out — the
        // evidence tool picks the least-available nodes for those itself.
        std::vector<std::string> analysis_nodes(const json &f)
        {
            std::vector<std::string> nodes;
            if (f.contains("incident") && f["incident"].is_object())
                nodes = str_array_field(f["incident"], "nodes");
            if (nodes.empty())
                nodes.push_back(str_field(f, "node_url"));
            nodes.erase(std::remove_if(nodes.begin(), nodes.end(),
                                       [](const std::string &n)
                                       { return n.empty() || n == "network"; }),
                        nodes.end());
            if (nodes.size() > kAnalysisMaxNodes)
                nodes.resize(kAnalysisMaxNodes);
            return nodes;
        }

        // A Truncated generation ends mid-sentence; keep it only up to the last
        // complete sentence or line.
        std::string last_complete_sentence(const std::string &text)
        {
            const auto end = text.find_last_of(".\n");
            return end == std::string::npos ? "" : text.substr(0, end + 1);
        }

    } // namespace

    NetAlertPump::NetAlertPump(std::shared_ptr<McpClient> mcp,
                               std::shared_ptr<LlmClient> llm,
                               std::shared_ptr<PluginClient> plugin,
                               Config cfg)
        : mcp_(std::move(mcp)),
          llm_(std::move(llm)),
          plugin_(std::move(plugin)),
          cfg_(std::move(cfg)),
          sessions_(cfg_.session_ids)
    {
        if (cfg_.persona.empty())
        {
            // No configured persona: pick the built-in that matches the queue this
            // pump drives. A news queue (news_wait_alert) narrated as a network
            // monitor yields generic "alert triggered" texts — key on the tool.
            cfg_.persona =
                (cfg_.wait_tool_name.find("news") != std::string::npos)
                    ? kDefaultNewsPersona
                    : kDefaultPersona;
        }
    }

    NetAlertPump::~NetAlertPump() { stop(); }

    bool NetAlertPump::start()
    {
        if (!mcp_ || !llm_ || !plugin_)
        {
            LogLine() << "[net_alert_pump] disabled: missing dependency\n";
            return false;
        }
        bool expected = false;
        if (!started_.compare_exchange_strong(expected, true))
            return false;
        running_.store(true);
        analysis_cancel_.store(false);
        worker_ = std::thread([this]
                              { loop(); });
        analysis_worker_ = std::thread([this]
                                       { analysis_loop(); });
        const auto ids = session_ids();
        LogLine() << "[net_alert_pump] started; sessions=" << ids.size()
                  << (ids.empty() ? " (idle until alert_sessions adds one)" : "")
                  << "  wait_timeout_s=" << cfg_.wait_timeout_seconds
                  << "  charts=" << (cfg_.attach_charts ? "on" : "off")
                  << "  analysis="
                  << (cfg_.analysis_tool_name.empty()
                          ? std::string("off")
                          : cfg_.analysis_tool_name + " (timeout " +
                                std::to_string(cfg_.analysis_timeout_seconds) + "s)")
                  << "\n";
        return true;
    }

    std::vector<std::string> NetAlertPump::session_ids() const
    {
        std::lock_guard<std::mutex> lk(sessions_mu_);
        return sessions_;
    }

    void NetAlertPump::set_session_ids(std::vector<std::string> ids)
    {
        {
            std::lock_guard<std::mutex> lk(sessions_mu_);
            sessions_ = std::move(ids);
        }
        wake_cv_.notify_all(); // leave the empty-list idle wait promptly
    }

    bool NetAlertPump::add_session(const std::string &session_id)
    {
        {
            std::lock_guard<std::mutex> lk(sessions_mu_);
            if (std::find(sessions_.begin(), sessions_.end(), session_id) !=
                sessions_.end())
                return false;
            sessions_.push_back(session_id);
        }
        wake_cv_.notify_all();
        return true;
    }

    bool NetAlertPump::remove_session(const std::string &session_id)
    {
        std::lock_guard<std::mutex> lk(sessions_mu_);
        auto it = std::find(sessions_.begin(), sessions_.end(), session_id);
        if (it == sessions_.end())
            return false;
        sessions_.erase(it);
        return true;
    }

    std::vector<std::string> NetAlertPump::recipients_for_target(
        const std::vector<std::string> &configured,
        const std::string &target_session)
    {
        if (target_session.empty() || target_session == "global")
            return configured;
        const auto target = std::find(configured.begin(), configured.end(),
                                      target_session);
        if (target == configured.end())
            return {};
        return {*target};
    }

    std::vector<std::string> NetAlertPump::subscribed_recipients(
        const std::vector<std::string> &configured,
        const std::vector<std::string> &subscribed)
    {
        // Intersect in `configured` order: the provider computed `subscribed` from
        // the list we sent on the poll, but a concurrent alert_sessions edit may
        // have dropped one since, and we must never send to a session we no longer
        // hold. An empty result means every intended recipient has muted this
        // alert type (or unsubscribed) — the caller skips the finding.
        std::vector<std::string> out;
        for (const auto &id : configured)
            if (std::find(subscribed.begin(), subscribed.end(), id) !=
                subscribed.end())
                out.push_back(id);
        return out;
    }

    void NetAlertPump::stop()
    {
        if (!running_.exchange(false))
        {
            if (worker_.joinable())
                worker_.join();
            if (analysis_worker_.joinable())
                analysis_worker_.join();
            return;
        }
        analysis_cancel_.store(true); // abort an in-flight analysis generation
        wake_cv_.notify_all();
        {
            // Notify under the lock: the worker checks running_ inside its
            // predicate, so an unlocked notify could land between that check
            // and the wait and be lost.
            std::lock_guard<std::mutex> lk(analysis_mu_);
            analysis_cv_.notify_all();
        }
        if (worker_.joinable())
            worker_.join();
        if (analysis_worker_.joinable())
            analysis_worker_.join();
        {
            std::lock_guard<std::mutex> lk(analysis_mu_);
            analysis_queue_.clear();
        }
        started_.store(false);
    }

    void NetAlertPump::wait_or_stop(int secs)
    {
        std::unique_lock<std::mutex> lk(wake_mu_);
        wake_cv_.wait_for(lk, std::chrono::seconds(secs),
                          [this]
                          { return !running_.load(); });
    }

    void NetAlertPump::wait_for_sessions(int secs)
    {
        // The predicate must include the session list: set_session_ids /
        // add_session notify wake_cv_, but with a stop-only predicate the wait
        // swallowed that wake-up and idled out the full backoff anyway.
        std::unique_lock<std::mutex> lk(wake_mu_);
        wake_cv_.wait_for(lk, std::chrono::seconds(secs),
                          [this]
                          { return !running_.load() || !session_ids().empty(); });
    }

    void NetAlertPump::loop()
    {
        // Make sure our dedicated MCP session is handshaked before the first poll.
        if (!mcp_->started())
        {
            std::string err;
            if (!mcp_->start(&err))
            {
                LogLine() << "[net_alert_pump] initial MCP handshake failed: "
                          << err << " — will retry\n";
            }
        }
        while (running_.load())
        {
            enforce_analysis_deadline();
            // No recipients → don't poll at all. net_wait_alert consumes fired
            // findings, so polling with nowhere to send would silently drop them;
            // idling keeps them queued in the server's finding table until the
            // operator adds a session (which wakes this wait immediately).
            if (session_ids().empty())
            {
                wait_for_sessions(cfg_.reconnect_backoff_seconds);
                continue;
            }
            bool ok = false;
            try
            {
                ok = poll_once();
            }
            catch (const std::exception &e)
            {
                LogLine() << "[net_alert_pump] poll error: " << e.what() << "\n";
                ok = false;
            }
            if (!ok && running_.load())
            {
                // Transport failure or server down: re-handshake and back off so
                // we don't hot-spin against a dead server.
                std::string err;
                mcp_->start(&err);
                wait_or_stop(cfg_.reconnect_backoff_seconds);
            }
            // On success we loop straight back into the next long-poll (it blocks
            // server-side up to wait_timeout, so this is not a busy loop).
        }
        LogLine() << "[net_alert_pump] stopped; alerts_sent=" << alerts_sent_.load()
                  << "\n";
    }

    bool NetAlertPump::poll_once()
    {
        const std::string server_name =
            marker_name(mcp_->server_name(), cfg_.event_name);
        json args = json::object();
        args["timeout"] = cfg_.wait_timeout_seconds;
        if (!cfg_.severity_min.empty())
            args["severity_min"] = cfg_.severity_min;
        const std::vector<std::string> poll_sessions = session_ids();
        // Always publish the recipient list: the provider uses it to apply each
        // recipient's own alert-type subscription (e.g. a net_alert_prefs tool —
        // "stop sending RTT spike alerts", "suspend alerts for 3 hours") and hands
        // back the eligible recipients per finding. Providers that don't implement
        // subscriptions ignore the extra argument. Targeting of session-scoped
        // alerts still rides on consumer_id, hence the separate block below.
        args["session_ids"] = poll_sessions;
        if (!cfg_.ack_tool_name.empty())
        {
            args["consumer_id"] = cfg_.consumer_id;
            args["limit"] = cfg_.max_alerts_per_wake;
        }

        const auto timeout = std::chrono::seconds(cfg_.call_timeout_seconds);
        McpClient::CallResult cr =
            mcp_->call_tool(cfg_.wait_tool_name.empty() ? "net_wait_alert"
                                                        : cfg_.wait_tool_name,
                            args.dump(), timeout);

        json res;
        if (!result_struct(cr, &res))
        {
            if (!cr.ok)
            {
                LogLine() << "[net_alert_pump] net_wait_alert wire error: "
                          << cr.error << "\n";
                return false;
            }
            // Parseable but unexpected shape — treat as an empty wake, not a
            // transport failure (don't back off on a benign protocol hiccup).
            return true;
        }

        if (res.value("timed_out", false) || res.value("count", 0) == 0)
        {
            return true; // nothing fired this window; re-poll immediately
        }
        if (!res.contains("findings") || !res["findings"].is_array())
            return true;

        int sent = 0;
        std::vector<std::string> ack_ids;
        // Analyses for this batch are queued only after every alert in it has
        // been sent: an analysis generation that started mid-batch would make
        // the next narration (exclusive) wait for it.
        std::vector<AnalysisJob> analyses;
        for (const auto &f : res["findings"])
        {
            if (!running_.load())
                break;
            if (sent >= cfg_.max_alerts_per_wake)
            {
                LogLine() << "[net_alert_pump] capping batch at "
                          << cfg_.max_alerts_per_wake << " alerts this wake\n";
                break;
            }
            if (!f.is_object())
                continue;

            const std::string summary = f.value("summary", "");
            const std::string detector = f.value("detector", "");
            const std::string severity = f.value("severity", "");

            // The named MCP server is the ORIGINATOR of this alert — its wait tool
            // just returned a deterministic finding; the LLM below only narrates
            // it. Emit a provider-neutral EVT marker before starting narration so
            // the dashboard always renders MCP -> Analyst first. In particular,
            // news findings do not have a network `detector`, which made the old
            // `finding: detector=...` marker unparsable when it was empty.
            std::string finding = detector;
            if (finding.empty())
                finding = str_field(f, "story_id");
            if (finding.empty())
                finding = str_field(f, "id");
            if (finding.empty())
                finding = "unknown";
            LogLine() << "[bridge] EVT mcp_finding name=" << server_name
                      << " wait_tool="
                      << (cfg_.wait_tool_name.empty() ? "net_wait_alert"
                                                      : cfg_.wait_tool_name)
                      << " finding=" << finding
                      << " severity=" << (severity.empty() ? "unknown" : severity)
                      << "\n";

            // Resolve the audience BEFORE narrating: narration takes an exclusive
            // lock on the model, and an alert nobody is going to receive must not
            // pay for one. A provider that resolved the audience itself (one that
            // applies each session's alert-type subscription at lease time) wins;
            // otherwise fall back to plain target routing.
            const std::vector<std::string> configured = session_ids();
            const std::string target_session = str_field(f, "session_id");
            std::vector<std::string> recipients =
                f.contains("recipient_session_ids")
                    ? subscribed_recipients(configured,
                                            str_array_field(f, "recipient_session_ids"))
                    : recipients_for_target(configured, target_session);
            if (recipients.empty())
            {
                // Either the recipient list changed after the lease, or every
                // remaining recipient has muted this alert type. Leave the finding
                // unacked so it resurfaces if that changes; such a provider already drops
                // (and acks) alerts nobody subscribes to, so this is the narrow
                // race, not the steady state.
                continue;
            }

            // Lead the operator alert with a severity icon (🛑/⚠️/✅/ℹ️) + a space.
            const std::string finding_json = f.dump();
            std::string text =
                severity_icon(severity, summary) + " " + narrate(finding_json, summary);

            // News findings carry a citable article — append the exact title,
            // source, and link deterministically (never via the model).
            text += citation_for(f);

            // Optional chart — never for info/recovery notices. Observed anomalies
            // get a last-hour chart; a predictive finding a horizon-sized forecast.
            std::string image_b64, image_type;
            if (cfg_.attach_charts && severity != "info")
            {
                std::string kind, window, metric;
                if (chart_spec_for(f, &kind, &window, &metric))
                    image_b64 = fetch_chart(kind, window, metric, &image_type);
            }

            // Fan out: one send_text per recipient session. Each call rides its
            // own daemon SendText, so the alert is encrypted with that session's
            // key and posted to that session's derived relay address — recipients
            // share nothing on the wire. Snapshot per finding so a concurrent
            // alert_sessions edit applies from the next finding on.
            int delivered = 0;
            std::vector<std::string> delivered_to;
            for (const std::string &sid : recipients)
            {
                PluginClient::SendTextResult sr = plugin_->send_text(
                    sid, text, /*message_id=*/{},
                    PluginClient::kDaemonAckTimeout, /*suppress_push=*/false,
                    image_b64, image_type);
                if (sr.ok)
                {
                    alerts_sent_.fetch_add(1);
                    ++delivered;
                    delivered_to.push_back(sid);
                }
                else
                {
                    LogLine() << "[net_alert_pump] send_text failed: " << sr.error
                              << " (detector=" << detector
                              << " session=" << sid.substr(0, 8) << "...)\n";
                    // A delivery failure (not_bound / connection_lost) is not a
                    // server problem; don't trigger an MCP re-handshake for it.
                }
            }
            if (delivered > 0 && !cfg_.analysis_tool_name.empty() &&
                wants_analysis(finding_json))
            {
                analyses.push_back(
                    {finding_json, std::move(delivered_to),
                     std::chrono::steady_clock::now() +
                         std::chrono::seconds(cfg_.analysis_timeout_seconds)});
            }
            if (delivered > 0)
            {
                ++sent;
                LogLine() << "[bridge] EVT mcp_alert_sent name=" << server_name
                          << " finding=" << finding
                          << " severity=" << (severity.empty() ? "unknown" : severity)
                          << " recipients=" << delivered << "/" << recipients.size()
                          << " chart=" << (image_b64.empty() ? "false" : "true")
                          << "\n";
            }
            if (!cfg_.ack_tool_name.empty() && !recipients.empty() &&
                delivered == static_cast<int>(recipients.size()))
            {
                const std::string alert_id = str_field(f, "alert_id");
                if (!alert_id.empty())
                    ack_ids.push_back(alert_id);
            }
        }
        // Before the ack: a failed ack must not cost the operator the analysis
        // of alerts that did reach them.
        queue_analyses(std::move(analyses));
        if (!cfg_.ack_tool_name.empty() && !ack_ids.empty())
        {
            json ack_args = {{"consumer_id", cfg_.consumer_id},
                             {"alert_ids", ack_ids}};
            McpClient::CallResult ack = mcp_->call_tool(
                cfg_.ack_tool_name, ack_args.dump(), timeout);
            json ack_result;
            if (!result_struct(ack, &ack_result))
            {
                LogLine() << "[net_alert_pump] alert ack failed: "
                          << (ack.error.empty() ? "unexpected response" : ack.error)
                          << "\n";
                return false;
            }
        }
        return true;
    }

    std::string NetAlertPump::narrate(const std::string &finding_json,
                                      const std::string &fallback_summary)
    {
        ChatCompletionRequest req;
        req.messages.push_back({"system", cfg_.persona, {}, {}, {}});
        req.messages.push_back(
            {"user", "Monitoring finding:\n" + finding_json, {}, {}, {}});
        req.max_tokens = cfg_.narration_max_tokens;
        req.temperature = 0.2;
        req.reasoning_effort = "low"; // keep "thinking" models from stalling
        // Narrate exclusively: drain any in-flight generation and hold off new
        // ones until this completes, so a user message landing on a chat skill
        // can't interleave with (truncate) the alert mid-stream. Combined with
        // the single-threaded poll loop, alerts are narrated strictly one at a
        // time. The next finding waits in the server's finding table (the durable
        // queue) and arrives on the following net_wait_alert poll.
        req.exclusive = true;

        ChatCompletionResult r = llm_->chat_completion(req);
        // Only accept a cleanly-finished completion. A Truncated result is where the
        // half-written fragments ("Clock", "Traffic anomaly") come from — a thinking
        // model burns the token budget and the visible answer is cut off mid-phrase.
        // We never ship that: fall through to the deterministic summary so the
        // operator gets exactly one complete alert per finding.
        std::string text;
        if (r.status == ChatCompletionStatus::Ok)
        {
            text = r.content;
        }
        // Trim surrounding whitespace the model sometimes adds.
        const auto a = text.find_first_not_of(" \t\r\n");
        const auto b = text.find_last_not_of(" \t\r\n");
        if (a != std::string::npos)
            text = text.substr(a, b - a + 1);
        else
            text.clear();

        // Guard against a degenerate "answer" that slipped through as Ok: a bare
        // word or two with no sentence is the same unusable fragment. Require at
        // least a short, whitespace-containing phrase before trusting it.
        const bool looks_complete =
            text.size() >= 12 && text.find_first_of(" \t") != std::string::npos;

        if (!looks_complete)
        {
            // Model unreachable / empty / truncated fragment — ship the deterministic
            // summary so the operator still gets the (complete) alert. Narration is
            // additive, never required.
            return fallback_summary.empty()
                       ? std::string("Alert fired (no detail available).")
                       : fallback_summary;
        }
        return text;
    }

    std::string NetAlertPump::fetch_chart(const std::string &kind,
                                          const std::string &window,
                                          const std::string &metric,
                                          std::string *image_type)
    {
        json args = json::object();
        args["kind"] = kind;
        args["window"] = window;
        if (!metric.empty())
            args["metric"] = metric;
        McpClient::CallResult cr = mcp_->call_tool(
            "net_chart", args.dump(),
            std::chrono::seconds(cfg_.call_timeout_seconds));
        json res;
        if (!result_struct(cr, &res))
            return "";
        if (!res.contains("image_b64") || !res["image_b64"].is_string())
            return "";
        if (image_type)
            *image_type = res.value("image_type", "png");
        return res["image_b64"].get<std::string>();
    }

    // ---- Critical-alert analysis ---------------------------------------------

    bool NetAlertPump::wants_analysis(const std::string &finding_json)
    {
        json f = json::parse(finding_json, nullptr, /*allow_exceptions=*/false);
        if (!f.is_object() || str_field(f, "severity") != "critical")
            return false;
        // Recovery notices are `info` today; guard anyway so a severity change
        // upstream can never trigger an analysis of a node that just came back.
        return str_field(f, "summary").find("recovered") == std::string::npos;
    }

    std::string NetAlertPump::news_citation(const std::string &finding_json)
    {
        json f = json::parse(finding_json, nullptr, /*allow_exceptions=*/false);
        return f.is_object() ? citation_for(f) : std::string();
    }

    void NetAlertPump::queue_analyses(std::vector<AnalysisJob> jobs)
    {
        if (jobs.empty())
            return;
        const auto now = std::chrono::steady_clock::now();
        const auto repeat = std::chrono::seconds(std::max(0, cfg_.analysis_repeat_seconds));
        std::lock_guard<std::mutex> lk(analysis_mu_);
        for (auto it = analysed_at_.begin(); it != analysed_at_.end();)
            it = (now - it->second >= repeat) ? analysed_at_.erase(it) : std::next(it);
        for (auto &job : jobs)
        {
            json f = json::parse(job.finding_json, nullptr, false);
            std::string key = str_field(f, "detector");
            for (const auto &node : analysis_nodes(f))
                key += "|" + node;
            if (analysed_at_.count(key))
            {
                LogLine() << "[net_alert_pump] analysis skipped: " << key
                          << " already analysed within "
                          << cfg_.analysis_repeat_seconds << "s\n";
                continue;
            }
            if (analysis_queue_.size() >= kMaxQueuedAnalyses)
            {
                LogLine() << "[net_alert_pump] analysis dropped: queue full ("
                          << kMaxQueuedAnalyses << ") for " << key << "\n";
                continue;
            }
            analysed_at_[key] = now;
            analysis_queue_.push_back(std::move(job));
        }
        analysis_cv_.notify_one();
    }

    void NetAlertPump::enforce_analysis_deadline()
    {
        const std::int64_t deadline = analysis_deadline_ms_.load();
        if (deadline == 0)
            return;
        const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
        if (now > deadline && !analysis_cancel_.exchange(true))
            LogLine() << "[net_alert_pump] analysis deadline passed — aborting\n";
    }

    void NetAlertPump::analysis_loop()
    {
        // LlmClient aborts this thread's generation (transfer or slot wait)
        // when the token is set: stop() and the deadline watchdog use it.
        g_dispatch_cancel_token = &analysis_cancel_;
        while (true)
        {
            AnalysisJob job;
            {
                std::unique_lock<std::mutex> lk(analysis_mu_);
                analysis_cv_.wait(lk, [this]
                                  { return !running_.load() || !analysis_queue_.empty(); });
                if (!running_.load())
                    break;
                job = std::move(analysis_queue_.front());
                analysis_queue_.pop_front();
            }
            analysis_deadline_ms_.store(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    job.deadline.time_since_epoch())
                    .count());
            analysis_cancel_.store(false);
            if (!running_.load()) // stop() raced the reset above
                break;
            try
            {
                const std::string text = analyze_finding(job.finding_json, job.deadline);
                // Only sessions we still hold: alert_sessions may have removed one
                // while the analysis ran.
                const auto recipients = subscribed_recipients(session_ids(), job.recipients);
                std::size_t delivered = 0;
                for (const std::string &sid : recipients)
                {
                    if (!running_.load())
                        break;
                    const auto sr = plugin_->send_text(sid, text, /*message_id=*/{},
                                                       PluginClient::kDaemonAckTimeout,
                                                       /*suppress_push=*/false, /*image_b64=*/{},
                                                       /*image_type=*/{}, /*expires_at=*/0,
                                                       /*retry=*/true);
                    if (sr.ok)
                    {
                        analyses_sent_.fetch_add(1);
                        ++delivered;
                    }
                    else
                    {
                        LogLine() << "[net_alert_pump] analysis send_text failed: "
                                  << sr.error << " (session=" << sid.substr(0, 8)
                                  << "...)\n";
                    }
                }
                LogLine() << "[bridge] EVT mcp_analysis_sent name="
                          << marker_name(mcp_->server_name(), cfg_.event_name)
                          << " recipients=" << delivered << "/" << recipients.size()
                          << "\n";
            }
            catch (const std::exception &e)
            {
                LogLine() << "[net_alert_pump] analysis error: " << e.what() << "\n";
            }
            analysis_deadline_ms_.store(0);
        }
        analysis_deadline_ms_.store(0);
        g_dispatch_cancel_token = nullptr;
    }

    std::string NetAlertPump::analyze_finding(
        const std::string &finding_json,
        std::chrono::steady_clock::time_point deadline)
    {
        json f = json::parse(finding_json, nullptr, /*allow_exceptions=*/false);
        if (!f.is_object())
            f = json::object();
        const std::string title =
            "🔎 Analysis — " + utf8_clamp(str_field(f, "summary"), kAnalysisTitleMaxBytes, "…");
        const std::string timeout_reason =
            "timed out after " + std::to_string(cfg_.analysis_timeout_seconds / 60) + " min";

        // 1. Evidence (deterministic, from the MCP server).
        std::string reason;
        json evidence;
        if (remaining(deadline).count() <= 0)
        {
            reason = timeout_reason;
        }
        else
        {
            json args = {{"detector", str_field(f, "detector")},
                         {"hours", cfg_.analysis_hours}};
            const auto nodes = analysis_nodes(f);
            if (!nodes.empty())
                args["nodes"] = nodes;
            const McpClient::CallResult cr =
                mcp_->call_tool(cfg_.analysis_tool_name, args.dump(), remaining(deadline));
            if (!result_struct(cr, &evidence))
            {
                reason = cr.error == "timeout" ? timeout_reason
                         : cr.ok               ? "the evidence tool returned an error"
                                               : "the MCP server is unreachable (" + cr.error + ")";
                evidence = json();
            }
        }
        if (!evidence.is_object())
        {
            LogLine() << "[net_alert_pump] analysis: no evidence — " << reason << "\n";
            return title + "\nCould not analyse this alert: " + reason + ".";
        }

        // 2. The model explains the evidence.
        std::string text;
        const auto left = std::chrono::duration_cast<std::chrono::seconds>(remaining(deadline));
        if (left.count() <= 0)
        {
            reason = timeout_reason;
        }
        else
        {
            ChatCompletionRequest req;
            req.messages.push_back(
                {"system",
                 cfg_.analysis_persona.empty() ? kDefaultAnalysisPersona
                                               : cfg_.analysis_persona,
                 {},
                 {},
                 {}});
            req.messages.push_back(
                {"user",
                 "Critical alert:\n" + f.dump() + "\n\nEvidence (net_analyze):\n" +
                     without_raw_timestamps(evidence).dump(),
                 {},
                 {},
                 {}});
            req.max_tokens = cfg_.analysis_max_tokens;
            req.temperature = 0.2;
            req.reasoning_effort = "low";
            req.timeout = left; // the watchdog covers the wait for a model slot
            const ChatCompletionResult r = llm_->chat_completion(req);
            if (r.status == ChatCompletionStatus::Ok)
                text = trim(r.content);
            else if (r.status == ChatCompletionStatus::Truncated)
                text = trim(last_complete_sentence(r.content));
            if (text.size() < 40 || text.find(' ') == std::string::npos)
            {
                text.clear();
                reason = remaining(deadline).count() <= 0 || r.status == ChatCompletionStatus::Timeout
                             ? timeout_reason
                         : r.error_message.empty() ? "the model returned no usable answer"
                                                   : "model error: " + r.error_message;
            }
        }
        if (!text.empty())
            return title + "\n" + text;

        // 3. Fallback: the deterministic highlights, labelled as such.
        LogLine() << "[net_alert_pump] analysis: model unavailable — " << reason << "\n";
        std::string out = title;
        for (const auto &line : str_array_field(evidence, "highlights"))
            out += "\n• " + line;
        out += "\n(Automatic analysis unavailable: " + reason + ". Evidence only.)";
        return out;
    }

} // namespace y_llm_bridge
