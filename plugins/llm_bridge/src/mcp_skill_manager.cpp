// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include "y_llm_bridge/mcp_skill_manager.h"

#include "y_llm_bridge/alert_sessions_tool.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/log_line.h"
#include "y_llm_bridge/mcp_sampling_receiver.h"
#include "y_llm_bridge/mcp_tool.h"
#include "y_llm_bridge/net_alert_pump.h"
#include "y_llm_bridge/plugin_client.h"
#include "y_llm_bridge/skill.h"
#include "y_llm_bridge/skill_agent.h"
#include "y_llm_bridge/y_mcp_client.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <iostream>
#include <unordered_set>
#include <utility>

namespace y_llm_bridge
{
    namespace
    {
        const std::unordered_set<std::string> &reserved_skill_names()
        {
            // Include every bridge static name as well as every daemon built-in. The
            // explicit Stage-1 requirements are a subset; reserving the full command
            // surface prevents a healthy MCP server from shadowing any local skill.
            static const std::unordered_set<std::string> names = {
                "agent", "clear", "chat", "summarize", "translate",
                "code-review", "echo", "help", "skills", "whoami", "sessions",
                "bind", "unbind"};
            return names;
        }

        // A stable, order-independent fingerprint of the advertised tool surface
        // (name + description + input schema of every tool). Two servers/handshakes
        // with the same tools produce the same string, so a stable server never trips
        // a republish; a server that gains/loses/edits a tool does. Sorted so a mere
        // reordering by the server is not mistaken for a change.
        std::string tool_surface_signature(const std::vector<McpToolInfo> &tools)
        {
            std::vector<std::string> parts;
            parts.reserve(tools.size());
            for (const auto &tool : tools)
            {
                parts.push_back(tool.name + '\x1f' + tool.description + '\x1f' + tool.input_schema_json);
            }
            std::sort(parts.begin(), parts.end());
            std::string signature;
            for (const auto &part : parts)
            {
                signature += part;
                signature += '\x1e';
            }
            return signature;
        }

        std::string event_name(const std::string &discovered,
                               const std::string &hint)
        {
            auto safe_token = [](const std::string &value)
            {
                return !value.empty() && std::all_of(
                                             value.begin(), value.end(), [](unsigned char ch)
                                             { return std::isalnum(ch) || ch == '-' || ch == '_'; });
            };
            if (safe_token(discovered))
                return discovered;
            if (safe_token(hint))
                return hint;
            return "unknown";
        }

        std::string endpoint_label(const McpServerConfig &config)
        {
            return config.transport == "y" ? "y:" + config.y_server : config.url;
        }

    } // namespace

    struct McpSkillManager::ServerState
    {
        explicit ServerState(McpServerConfig value) : config(std::move(value)) {}

        McpServerConfig config;
        std::shared_ptr<McpClient> client;
        std::shared_ptr<NetAlertPump> alert_pump;
        // GET SSE sampling loop on the *tools* client session (never the
        // alert-pump client; y-news captures the session from tool traffic).
        std::shared_ptr<McpSamplingReceiver> sampling;
        std::string name;
        std::size_t tool_count = 0;
        std::uint32_t failures = 0;
        // Consecutive failed activate() attempts while the server is down. Drives
        // the reconnect backoff, which is deliberately independent of
        // health_interval_seconds: a HEALTHY server only needs an occasional ping,
        // but a DOWN one (or one racing the daemon Register at startup) must retry
        // promptly or the skill is missing for a whole health interval.
        std::uint32_t connect_attempts = 0;
        // Successful-heartbeat count since the last tool-surface refresh check, so
        // the refresh runs every ceil(refresh_interval / health_interval) polls
        // (a poll counter, not wall time, keeps poll_once deterministic in tests).
        std::uint32_t polls_since_refresh = 0;
        // Signature of the tool surface last published; maybe_refresh compares a
        // fresh probe against it to decide whether a republish is warranted.
        std::string tool_signature;
        bool up = false;
        bool published = false;
        bool invalid_name_logged = false;
        bool disabled_skill_logged = false;
        bool local_conflict_logged = false;
        bool publication_rejected_logged = false;
    };

    McpSkillManager::McpSkillManager(Options options)
        : options_(std::move(options))
    {
        servers_.reserve(options_.mcp.servers.size());
        for (const auto &config : options_.mcp.servers)
        {
            if (config.enabled)
            {
                servers_.push_back(std::make_unique<ServerState>(config));
            }
        }
    }

    McpSkillManager::~McpSkillManager() { stop(); }

    bool McpSkillManager::start()
    {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true))
            return false;
        monitor_ = std::thread([this]
                               { monitor_loop(); });
        return true;
    }

    void McpSkillManager::stop()
    {
        running_.store(false);
        wake_cv_.notify_all();
        if (monitor_.joinable())
            monitor_.join();

        std::lock_guard<std::mutex> lock(state_mu_);
        for (auto &state : servers_)
            deactivate(*state, false);
    }

    // 2s, 4s, 8s, 16s, then hold at 30s. Bounded so a permanently dead endpoint
    // settles into a slow retry instead of hammering the relay.
    std::uint32_t McpSkillManager::reconnect_backoff_seconds(std::uint32_t attempts)
    {
        const std::uint32_t shift = std::min<std::uint32_t>(attempts, 5u);
        const std::uint32_t secs = 1u << shift; // 1,2,4,8,16,32
        return std::min<std::uint32_t>(30u, std::max<std::uint32_t>(2u, secs));
    }

    // A down server sets the cadence, because it is the only state where waiting
    // costs the operator a missing skill. Once everything is up we fall back to
    // health_interval_seconds, which is what the quiet steady state should cost.
    std::chrono::seconds McpSkillManager::next_wake_interval() const
    {
        std::uint32_t soonest = 0;
        for (const auto &owned : servers_)
        {
            if (owned->up)
                continue;
            const std::uint32_t secs =
                reconnect_backoff_seconds(owned->connect_attempts);
            if (soonest == 0 || secs < soonest)
                soonest = secs;
        }
        if (soonest > 0)
            return std::chrono::seconds(soonest);
        return std::chrono::seconds(
            std::max<std::uint32_t>(1, options_.mcp.health_interval_seconds));
    }

    void McpSkillManager::monitor_loop()
    {
        while (running_.load())
        {
            poll_once();
            std::unique_lock<std::mutex> lock(wake_mu_);
            std::chrono::seconds interval{1};
            {
                std::lock_guard<std::mutex> slock(state_mu_);
                interval = next_wake_interval();
            }
            wake_cv_.wait_for(lock, interval,
                              [this]
                              { return !running_.load(); });
        }
    }

    void McpSkillManager::poll_once()
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        for (auto &owned : servers_)
        {
            auto &state = *owned;
            try
            {
                if (!state.up)
                {
                    activate(state);
                    continue;
                }

                std::string err;
                if (state.client && state.client->ping(&err))
                {
                    state.failures = 0;
                    if (!state.published)
                        try_publish(state);
                    else
                        maybe_refresh(state);
                    continue;
                }

                ++state.failures;
                LogLine() << "[mcp_manager] ping failed: name="
                          << event_name(state.name, state.config.name_hint)
                          << " url=" << endpoint_label(state.config)
                          << " failure=" << state.failures << "/"
                          << std::max<std::uint32_t>(1, options_.mcp.health_failures)
                          << " error=" << err << "\n";
                if (state.failures >=
                    std::max<std::uint32_t>(1, options_.mcp.health_failures))
                {
                    deactivate(state, true);
                }
            }
            catch (const std::exception &e)
            {
                LogLine() << "[mcp_manager] state transition failed: url="
                          << endpoint_label(state.config)
                          << " error=" << e.what() << "\n";
            }
        }
    }

    void McpSkillManager::activate(ServerState &state)
    {
        if (!state.client)
            state.client = make_client(state.config, false);
        if (!state.client)
            return;

        std::string err;
        if (!state.client->start(&err))
        {
            ++state.connect_attempts;
            LogLine() << "[mcp_manager] connect failed: name_hint="
                      << (state.config.name_hint.empty() ? "-"
                                                         : state.config.name_hint)
                      << " url=" << endpoint_label(state.config)
                      << " attempt=" << state.connect_attempts
                      << " retry_in=" << reconnect_backoff_seconds(state.connect_attempts) << "s"
                      << " error=" << err << "\n";
            return;
        }

        state.up = true;
        state.failures = 0;
        state.connect_attempts = 0;
        state.name = state.client->server_name();
        state.tool_count = state.client->tools().size();
        state.invalid_name_logged = false;
        state.disabled_skill_logged = false;
        state.local_conflict_logged = false;
        state.publication_rejected_logged = false;

        if (state.config.alert_pump)
        {
            if (!state.alert_pump)
            {
                NetAlertPump::Config pump_config;
                pump_config.session_ids = state.config.alert_session_ids;
                pump_config.wait_tool_name = state.config.alert_wait_tool;
                pump_config.ack_tool_name = state.config.alert_ack_tool;
                // Seamless upgrade for existing configs: opt into the durable
                // lease/ack protocol when discovery proves the matching ack tool is
                // present. Covers both queues — news_wait_alert -> news_ack_alert
                // and net_wait_alert -> net_ack_alert — so an unchanged config on a
                // server that now exposes the ack tool stops dropping alerts on a
                // failed/absent send instead of the old drain-on-read behaviour.
                if (pump_config.ack_tool_name.empty())
                {
                    std::string want_ack;
                    if (pump_config.wait_tool_name == "news_wait_alert")
                        want_ack = "news_ack_alert";
                    else if (pump_config.wait_tool_name == "net_wait_alert")
                        want_ack = "net_ack_alert";
                    if (!want_ack.empty())
                    {
                        const auto tools = state.client->tools();
                        const auto ack = std::find_if(
                            tools.begin(), tools.end(),
                            [&](const McpToolInfo &tool)
                            {
                                return tool.name == want_ack;
                            });
                        if (ack != tools.end())
                            pump_config.ack_tool_name = want_ack;
                    }
                }
                pump_config.event_name =
                    event_name(state.name, state.config.name_hint);
                pump_config.consumer_id = state.config.alert_consumer_id.empty()
                                              ? state.name
                                              : state.config.alert_consumer_id;
                pump_config.persona = state.config.alert_persona;
                pump_config.severity_min = state.config.alert_severity_min;
                pump_config.wait_timeout_seconds =
                    state.config.alert_wait_timeout_seconds;
                pump_config.call_timeout_seconds =
                    state.config.alert_call_timeout_seconds;
                pump_config.attach_charts = state.config.alert_attach_charts;
                pump_config.max_alerts_per_wake = state.config.alert_max_per_wake;
                pump_config.reconnect_backoff_seconds =
                    state.config.alert_reconnect_backoff_seconds;
                pump_config.narration_max_tokens =
                    state.config.alert_narration_max_tokens;
                // Critical-alert analysis: on only for a network queue whose
                // server actually exposes the evidence tool.
                if (state.config.alert_analysis &&
                    pump_config.wait_tool_name == "net_wait_alert")
                {
                    const auto tools = state.client->tools();
                    if (std::any_of(tools.begin(), tools.end(),
                                    [](const McpToolInfo &tool)
                                    { return tool.name == "net_analyze"; }))
                    {
                        pump_config.analysis_tool_name = "net_analyze";
                    }
                }
                pump_config.analysis_timeout_seconds =
                    state.config.alert_analysis_timeout_seconds;
                auto pump_client = make_client(state.config, true, state.name);
                state.alert_pump = std::make_shared<NetAlertPump>(
                    std::move(pump_client), options_.llm, options_.plugin,
                    std::move(pump_config));
            }
            (void)state.alert_pump->start();
        }

        // Open the sampling GET stream on the same session we just
        // handshook (capability already advertised when sampling_enabled).
        if (state.config.sampling.enabled && options_.llm)
        {
            // Direct HTTP owns a local GET SSE receiver. Y transport receives
            // mcp.server_request envelopes through YSamplingResponder instead.
            if (state.config.transport != "y")
            {
                if (!state.sampling)
                {
                    McpSamplingReceiver::Config scfg;
                    scfg.max_per_minute =
                        state.config.sampling.max_per_minute;
                    scfg.max_queue_wait_seconds =
                        state.config.sampling.max_queue_wait_seconds;
                    scfg.max_tokens = state.config.sampling.max_tokens;
                    scfg.reconnect_backoff_seconds =
                        std::max(
                            1,
                            state.config.alert_reconnect_backoff_seconds);
                    scfg.prime_tool = state.config.sampling.prime_tool;
                    scfg.prime_timeout_seconds =
                        static_cast<int>(std::max<std::uint32_t>(
                            1, state.config.timeout_seconds));
                    if (options_.llm->config().default_model.size())
                        scfg.model_name =
                            options_.llm->config().default_model;
                    // Attribute sampling EVTs to the exact node mcp_up renders.
                    scfg.event_name =
                        event_name(state.name, state.config.name_hint);
                    state.sampling =
                        std::make_shared<McpSamplingReceiver>(
                            state.client, options_.llm,
                            std::move(scfg));
                }
                (void)state.sampling->start();
            }
            if (state.config.transport == "y" &&
                !state.config.sampling.prime_tool.empty())
            {
                const auto timeout = std::chrono::seconds(
                    std::max<std::uint32_t>(1, state.config.timeout_seconds));
                const auto prime = state.client->call_tool(
                    state.config.sampling.prime_tool, "{}", timeout);
                const auto prime_json = nlohmann::json::parse(
                    prime.response_json, nullptr, /*allow_exceptions=*/false);
                const bool prime_ok = prime.ok && prime_json.is_object() &&
                                      !prime_json.contains("error");
                if (!prime_ok)
                {
                    LogLine() << "[mcp_manager] sampling prime failed: name="
                              << state.name << " tool="
                              << state.config.sampling.prime_tool << " error="
                              << prime.error << "\n";
                }
            }
            LogLine() << "[mcp_manager] sampling enabled: name="
                      << event_name(state.name, state.config.name_hint)
                      << " max_per_minute=" << state.config.sampling.max_per_minute
                      << " max_tokens=" << state.config.sampling.max_tokens
                      << "\n";
        }

        try_publish(state);
        LogLine() << "EVT mcp_up name="
                  << event_name(state.name, state.config.name_hint)
                  << " url=" << endpoint_label(state.config)
                  << " tools=" << state.tool_count << "\n";
    }

    void McpSkillManager::deactivate(ServerState &state, bool emit_event)
    {
        const std::string old_name = state.name;
        if (state.published)
        {
            if (options_.remove_skill)
            {
                (void)options_.remove_skill(old_name);
            }
            else if (options_.plugin)
            {
                (void)options_.plugin->remove_skill_live(old_name);
            }
            auto owner = published_names_.find(old_name);
            if (owner != published_names_.end() && owner->second == &state)
            {
                published_names_.erase(owner);
            }
        }
        state.published = false;
        if (state.sampling)
            state.sampling->stop();
        if (state.alert_pump)
            state.alert_pump->stop();
        state.up = false;
        state.failures = 0;
        if (emit_event)
        {
            LogLine() << "EVT mcp_down name="
                      << event_name(old_name, state.config.name_hint)
                      << " url=" << endpoint_label(state.config) << "\n";
        }
    }

    void McpSkillManager::try_publish(ServerState &state)
    {
        if (!state.up || state.published)
            return;

        std::string reason;
        if (!is_valid_skill_name(state.name, &reason))
        {
            if (!state.invalid_name_logged)
            {
                LogLine() << "[mcp_manager] skill rejected: discovered_name='"
                          << state.name << "' url="
                          << endpoint_label(state.config)
                          << " reason=" << reason
                          << "; MCP server remains connected without a skill\n";
                state.invalid_name_logged = true;
            }
            return;
        }

        const auto owner = published_names_.find(state.name);
        if (owner != published_names_.end() && owner->second != &state)
        {
            if (!state.local_conflict_logged)
            {
                LogLine() << "[mcp_manager] skill conflict: name=" << state.name
                          << " url=" << endpoint_label(state.config)
                          << "; another configured MCP endpoint already owns it\n";
                state.local_conflict_logged = true;
            }
            return;
        }
        state.local_conflict_logged = false;

        AgentSkillConfig skill_config = options_.skill_config
                                            ? options_.skill_config(state.name,
                                                                    state.client ? state.client->server_instructions()
                                                                                 : std::string{})
                                            : AgentSkillConfig{};
        if (!skill_config.enabled)
        {
            if (!state.disabled_skill_logged)
            {
                LogLine() << "[mcp_manager] skill disabled by config: name="
                          << state.name << " url="
                          << endpoint_label(state.config) << "\n";
                state.disabled_skill_logged = true;
            }
            return;
        }

        std::vector<std::shared_ptr<AgentTool>> tools = options_.common_tools;
        auto mcp_tools = make_mcp_tools(
            state.client, state.config.tool_timeout_seconds,
            static_cast<std::size_t>(std::max(512, skill_config.max_tool_result_chars)),
            state.name, state.alert_pump);
        tools.insert(tools.end(), mcp_tools.begin(), mcp_tools.end());
        if (state.alert_pump)
        {
            tools.push_back(std::make_shared<AlertSessionsTool>(state.alert_pump));
        }

        auto skill = std::make_shared<SkillAgent>(
            std::move(skill_config), options_.llm, store_for(state.name),
            std::move(tools), state.name, state.name + " MCP agent",
            "/" + state.name + " <question>");

        const bool published = options_.publish_skill
                                   ? options_.publish_skill(skill)
                                   : (options_.plugin && options_.plugin->add_skill_live(skill));
        if (!published)
        {
            if (!state.publication_rejected_logged)
            {
                LogLine() << "[mcp_manager] skill publication rejected: name="
                          << state.name << " url="
                          << endpoint_label(state.config)
                          << "; MCP server remains connected without a skill\n";
                state.publication_rejected_logged = true;
            }
            return;
        }
        state.publication_rejected_logged = false;
        state.published = true;
        // Record the exact surface we just published so maybe_refresh can detect a
        // later divergence. Kept in sync here (not only in activate) so a republish
        // re-baselines too.
        state.tool_count = state.client ? state.client->tools().size() : 0;
        state.tool_signature = state.client
                                   ? tool_surface_signature(state.client->tools())
                                   : std::string{};
        state.polls_since_refresh = 0;
        published_names_[state.name] = &state;
    }

    void McpSkillManager::maybe_refresh(ServerState &state)
    {
        // Runs only for an up+published server on the ping-success path. Generic:
        // every MCP server is treated identically; a stable one
        // simply never diverges and is never touched beyond the cheap probe.
        const std::uint32_t refresh_secs = options_.mcp.refresh_interval_seconds;
        if (refresh_secs == 0)
            return; // feature disabled by config
        const std::uint32_t interval =
            std::max<std::uint32_t>(1, options_.mcp.health_interval_seconds);
        const std::uint32_t every = std::max<std::uint32_t>(1, refresh_secs / interval);
        if (++state.polls_since_refresh < every)
            return;
        state.polls_since_refresh = 0;

        if (!state.client)
            return;
        std::vector<McpToolInfo> probed;
        std::string err;
        if (!state.client->list_tools_probe(&probed, &err))
        {
            // A read-only probe failed (stale session / transient network). Liveness
            // is the ping heartbeat's job — a genuinely down server trips the
            // failure path and reactivates — so here we just leave the current skill
            // in place and try again next interval. Never tear down on a probe miss.
            return;
        }
        if (tool_surface_signature(probed) == state.tool_signature)
            return; // no change

        LogLine() << "[mcp_manager] tool surface changed: name="
                  << event_name(state.name, state.config.name_hint)
                  << " url=" << endpoint_label(state.config) << " tools="
                  << state.tool_count << "->" << probed.size()
                  << "; republishing skill\n";
        republish(state);
    }

    void McpSkillManager::republish(ServerState &state)
    {
        // A full re-handshake refreshes tools + instructions + serverInfo.name, then
        // we drop and re-add the skill. Only reached when the surface actually
        // changed, so the (rare) churn never lands on a stable server.
        std::string err;
        if (!state.client || !state.client->start(&err))
        {
            LogLine() << "[mcp_manager] refresh handshake failed: url="
                      << endpoint_label(state.config) << " error=" << err
                      << "; keeping current skill\n";
            return; // signature unchanged → retried next interval
        }

        const std::string old_name = state.name;
        if (state.published)
        {
            if (options_.remove_skill)
            {
                (void)options_.remove_skill(old_name);
            }
            else if (options_.plugin)
            {
                (void)options_.plugin->remove_skill_live(old_name);
            }
            auto owner = published_names_.find(old_name);
            if (owner != published_names_.end() && owner->second == &state)
            {
                published_names_.erase(owner);
            }
            state.published = false;
        }

        // Adopt a renamed server (rare); the name-keyed ConversationStore for an
        // unchanged name is reused, so a refresh preserves the skill's history.
        const std::string new_name = state.client->server_name();
        if (!new_name.empty())
            state.name = new_name;
        state.invalid_name_logged = false;
        state.disabled_skill_logged = false;
        state.local_conflict_logged = false;
        state.publication_rejected_logged = false;

        try_publish(state); // re-baselines tool_count + tool_signature on success
        if (state.published)
        {
            LogLine() << "EVT mcp_refresh name="
                      << event_name(state.name, state.config.name_hint)
                      << " url=" << endpoint_label(state.config)
                      << " tools=" << state.tool_count << "\n";
        }
    }

    std::shared_ptr<ConversationStore>
    McpSkillManager::store_for(const std::string &name)
    {
        std::lock_guard<std::mutex> lock(stores_mu_);
        auto &store = stores_[name];
        if (!store)
            store = std::make_shared<ConversationStore>();
        return store;
    }

    std::vector<std::shared_ptr<ConversationStore>>
    McpSkillManager::clearable_stores() const
    {
        std::lock_guard<std::mutex> lock(stores_mu_);
        std::vector<std::shared_ptr<ConversationStore>> out;
        out.reserve(stores_.size());
        for (const auto &[name, store] : stores_)
        {
            (void)name;
            if (store)
                out.push_back(store);
        }
        return out;
    }

    std::shared_ptr<McpClient> McpSkillManager::make_client(
        const McpServerConfig &config, bool alert_client, const std::string &name)
    {
        McpClient::Config client_config;
        if (config.transport == "http")
            client_config.url = config.url;
        client_config.timeout_seconds = static_cast<int>(config.timeout_seconds);
        if (alert_client)
        {
            client_config.client_name = "y-llm-bridge-alerts";
            if (!name.empty())
                client_config.client_name += "-" + name;
            // Alert-pump sessions never advertise sampling — y-news captures the
            // tools-client session via tool calls, not the long-poll session.
        }
        else
        {
            client_config.sampling_enabled = config.sampling.enabled;
        }
        if (options_.client_factory)
        {
            return options_.client_factory(std::move(client_config));
        }
        if (config.transport == "y")
        {
            return std::make_shared<YMcpClient>(
                std::move(client_config), options_.envelope_transport,
                y_session_for(config, alert_client), config.y_server);
        }
        return std::make_shared<McpClient>(std::move(client_config));
    }

    void McpSkillManager::mark_session_down(const std::string &session_id)
    {
        if (session_id.empty())
            return;
        std::lock_guard<std::mutex> lock(state_mu_);
        for (auto &owned : servers_)
        {
            auto &state = *owned;
            if (state.config.transport != "y")
                continue;
            if (state.config.y_session_id != session_id &&
                state.config.y_alert_session_id != session_id)
            {
                continue;
            }
            if (!state.up)
                continue;
            LogLine() << "[mcp_manager] peer daemon reports the receptacle is "
                         "down: name="
                      << event_name(state.name,
                                    state.config.name_hint)
                      << " url=" << endpoint_label(state.config)
                      << " — unpublishing and reconnecting\n";
            deactivate(state, true);
        }
        wake_cv_.notify_all(); // retry now, not at the next health tick
    }

    std::size_t McpSkillManager::server_count() const
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        return servers_.size();
    }

    bool McpSkillManager::server_up(std::size_t index) const
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        return index < servers_.size() && servers_[index]->up;
    }

    bool McpSkillManager::skill_published(std::size_t index) const
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        return index < servers_.size() && servers_[index]->published;
    }

    bool McpSkillManager::is_valid_skill_name(const std::string &name,
                                              std::string *reason)
    {
        if (name.empty())
        {
            if (reason)
                *reason = "serverInfo.name is empty";
            return false;
        }
        if (reserved_skill_names().count(name))
        {
            if (reason)
                *reason = "name collides with a static or built-in skill";
            return false;
        }
        for (unsigned char ch : name)
        {
            if (!(std::isalnum(ch) || ch == '-' || ch == '_'))
            {
                if (reason)
                    *reason = "name contains non-command characters";
                return false;
            }
        }
        return true;
    }

    std::string McpSkillManager::y_session_for(
        const McpServerConfig &config, bool alert_client)
    {
        return alert_client ? config.y_alert_session_id : config.y_session_id;
    }

} // namespace y_llm_bridge
