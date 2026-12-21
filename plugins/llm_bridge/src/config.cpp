// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-llm-bridge config loader — see include/y_llm_bridge/config.h.
#include "y_llm_bridge/config.h"
#include "y_llm_bridge/log_line.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_set>

namespace y_llm_bridge
{
    namespace
    {
        using json = nlohmann::json;

        // Best-effort extractor: if `j` contains `key` and the value is the requested
        // type, write it into `out`. Any other shape (missing, wrong type, null) is
        // silently tolerated — the BridgeConfig defaults already cover the
        // fallback. We deliberately keep the parser permissive so users can prune
        // their config files to the keys they care about.
        void take_string(const json &j, const char *key, std::string &out)
        {
            if (j.contains(key) && j[key].is_string())
                out = j[key].get<std::string>();
        }
        void take_bool(const json &j, const char *key, bool &out)
        {
            if (j.contains(key) && j[key].is_boolean())
                out = j[key].get<bool>();
        }
        void take_int(const json &j, const char *key, int &out)
        {
            if (j.contains(key) && j[key].is_number_integer())
            {
                out = j[key].get<int>();
            }
            else if (j.contains(key) && j[key].is_number_unsigned())
            {
                out = static_cast<int>(j[key].get<unsigned>());
            }
        }
        void take_double(const json &j, const char *key, double &out)
        {
            if (j.contains(key) && j[key].is_number())
            {
                out = j[key].get<double>();
            }
        }

        AgentSkillConfigOverrides parse_agent_skill_overrides(const json &value)
        {
            AgentSkillConfigOverrides out;
            if (!value.is_object())
                return out;
            if (value.contains("enabled") && value["enabled"].is_boolean())
                out.enabled = value["enabled"].get<bool>();
            if (value.contains("system_prompt") && value["system_prompt"].is_string())
                out.system_prompt = value["system_prompt"].get<std::string>();
            if (value.contains("max_tokens") && value["max_tokens"].is_number_integer())
                out.max_tokens = value["max_tokens"].get<int>();
            if (value.contains("temperature") && value["temperature"].is_number())
                out.temperature = value["temperature"].get<double>();
            if (value.contains("history_turns") && value["history_turns"].is_number_integer())
                out.history_turns = value["history_turns"].get<int>();
            if (value.contains("max_iterations") && value["max_iterations"].is_number_integer())
                out.max_iterations = value["max_iterations"].get<int>();
            if (value.contains("max_tool_result_chars") &&
                value["max_tool_result_chars"].is_number_integer())
            {
                out.max_tool_result_chars = value["max_tool_result_chars"].get<int>();
            }
            if (value.contains("empty_retry_nudge") &&
                value["empty_retry_nudge"].is_string())
            {
                out.empty_retry_nudge = value["empty_retry_nudge"].get<std::string>();
            }
            return out;
        }

        bool is_static_skill_config(const std::string &name)
        {
            // "agent-mcp" is the removed pre-multi-MCP fallback block: nothing reads
            // it anymore, but installed configs may still carry it, so keep it out of
            // the per-server override map instead of treating it as a server name.
            return name == "chat" || name == "summarize" || name == "translate" ||
                   name == "code-review" || name == "code_review" ||
                   name == "agent" || name == "agent-mcp";
        }

        bool valid_y_session_id(const std::string &value)
        {
            return value.size() == 32 &&
                   std::all_of(value.begin(), value.end(), [](unsigned char ch)
                               { return (ch >= '0' && ch <= '9') ||
                                        (ch >= 'a' && ch <= 'f'); });
        }

        // Diagnostic label for one mcp.servers[] entry. Operators hand-edit these, so
        // name the entry the way it appears in their file; `fallback` is the array
        // index for an entry with nothing else to go on.
        std::string mcp_server_label(const McpServerConfig &out,
                                     const std::string &fallback)
        {
            if (!out.name_hint.empty())
                return out.name_hint;
            if (!out.y_server.empty())
                return out.y_server;
            if (!out.url.empty())
                return out.url;
            return fallback;
        }

        // A server the operator marked `enabled: true` that we are forcing off. This
        // is the only signal they get — the manager silently skips disabled entries,
        // so without it a typo'd session id just means a missing skill and no output.
        void disable_mcp_server(McpServerConfig &out,
                                const std::string &fallback_label,
                                const std::string &reason)
        {
            out.enabled = false;
            LogLine() << "[bridge] config: mcp server '"
                      << mcp_server_label(out, fallback_label)
                      << "' (transport \"" << out.transport << "\") disabled — "
                      << reason << "\n";
        }

        void parse_mcp_server(const json &value, McpServerConfig &out,
                              const std::string &entry_label)
        {
            take_bool(value, "enabled", out.enabled);
            take_string(value, "transport", out.transport);
            take_string(value, "url", out.url);
            take_string(value, "y_session_id", out.y_session_id);
            take_string(value, "y_alert_session_id", out.y_alert_session_id);
            take_string(value, "y_server", out.y_server);
            take_string(value, "name_hint", out.name_hint);
            take_bool(value, "alert_pump", out.alert_pump);
            take_string(value, "alert_wait_tool", out.alert_wait_tool);
            take_string(value, "alert_ack_tool", out.alert_ack_tool);
            take_string(value, "alert_consumer_id", out.alert_consumer_id);

            int timeout = static_cast<int>(out.timeout_seconds);
            take_int(value, "timeout_secs", timeout);
            take_int(value, "timeout_seconds", timeout);
            if (timeout > 0)
                out.timeout_seconds = static_cast<std::uint32_t>(timeout);

            int tool_timeout = static_cast<int>(out.tool_timeout_seconds);
            take_int(value, "tool_timeout_secs", tool_timeout);
            take_int(value, "tool_timeout_seconds", tool_timeout);
            if (tool_timeout > 0)
            {
                out.tool_timeout_seconds = static_cast<std::uint32_t>(tool_timeout);
            }

            auto add_session_id = [&out](const std::string &id)
            {
                if (id.empty())
                    return;
                auto &ids = out.alert_session_ids;
                if (std::find(ids.begin(), ids.end(), id) == ids.end())
                {
                    ids.push_back(id);
                }
            };
            if (value.contains("alert_session_ids") &&
                value["alert_session_ids"].is_array())
            {
                for (const auto &entry : value["alert_session_ids"])
                {
                    if (entry.is_string())
                        add_session_id(entry.get<std::string>());
                }
            }
            std::string legacy_session_id;
            take_string(value, "alert_session_id", legacy_session_id);
            add_session_id(legacy_session_id);

            take_string(value, "alert_severity_min", out.alert_severity_min);
            take_string(value, "alert_persona", out.alert_persona);
            take_int(value, "alert_wait_timeout_seconds",
                     out.alert_wait_timeout_seconds);
            take_int(value, "alert_call_timeout_seconds",
                     out.alert_call_timeout_seconds);
            // The upstream long-poll must finish before the bridge transport
            // deadline. Reserve 15 seconds for the two daemon/relay hops.
            out.alert_wait_timeout_seconds =
                std::clamp(out.alert_wait_timeout_seconds, 1, 60);
            // Slack between the upstream park and the bridge's own deadline. A local
            // HTTP long-poll returns within milliseconds of its window closing, so 15s
            // is ample. Over Y the reply crosses two POLLED relay hops: measured round
            // trips for a 30s park run 34-45s, i.e. right at the old 45s budget, which
            // showed up as recurring `net_wait_alert wire error: reply_timeout` and —
            // on a server without the lease/ack tools — silently dropped findings.
            const int relay_slack = (out.transport == "y") ? 45 : 15;
            out.alert_call_timeout_seconds = std::max(
                out.alert_call_timeout_seconds,
                out.alert_wait_timeout_seconds + relay_slack);
            take_bool(value, "alert_attach_charts", out.alert_attach_charts);
            take_int(value, "alert_max_per_wake", out.alert_max_per_wake);
            take_int(value, "alert_reconnect_backoff_seconds",
                     out.alert_reconnect_backoff_seconds);
            take_int(value, "alert_narration_max_tokens",
                     out.alert_narration_max_tokens);
            take_bool(value, "alert_analysis", out.alert_analysis);
            take_int(value, "alert_analysis_timeout_seconds",
                     out.alert_analysis_timeout_seconds);
            out.alert_analysis_timeout_seconds =
                std::max(60, out.alert_analysis_timeout_seconds);

            // Sampling policy — absent block keeps defaults (enabled=false).
            if (value.contains("sampling") && value["sampling"].is_object())
            {
                const auto &s = value["sampling"];
                take_bool(s, "enabled", out.sampling.enabled);
                take_string(s, "prime_tool", out.sampling.prime_tool);
                take_int(s, "max_per_minute", out.sampling.max_per_minute);
                take_int(s, "max_queue_wait_seconds",
                         out.sampling.max_queue_wait_seconds);
                take_int(s, "max_tokens", out.sampling.max_tokens);
                if (out.sampling.max_per_minute < 1)
                    out.sampling.max_per_minute = 1;
                out.sampling.max_queue_wait_seconds = std::clamp(
                    out.sampling.max_queue_wait_seconds, 0, 60);
                if (out.sampling.max_tokens < 16)
                    out.sampling.max_tokens = 16;
                if (out.sampling.max_tokens > 4096)
                    out.sampling.max_tokens = 4096;
            }

            if (out.transport == "y")
            {
                // The struct's HTTP default must never make a Y entry look direct.
                out.url.clear();
                if (out.name_hint.empty())
                    out.name_hint = out.y_server;
                if (out.enabled)
                {
                    std::string reason;
                    if (out.y_server.empty())
                    {
                        reason = "'y_server' is missing (it names the server in the "
                                 "receptacle's mcp.call config)";
                    }
                    else if (!valid_y_session_id(out.y_session_id))
                    {
                        reason = "'y_session_id' must be 32 lowercase hex characters, "
                                 "got '" +
                                 out.y_session_id + "'";
                    }
                    else if (out.alert_pump &&
                             !valid_y_session_id(out.y_alert_session_id))
                    {
                        reason = "'alert_pump' is on, so 'y_alert_session_id' must be "
                                 "32 lowercase hex characters, got '" +
                                 out.y_alert_session_id + "'";
                    }
                    if (!reason.empty())
                        disable_mcp_server(out, entry_label, reason);
                }
            }
            else if (out.transport == "http")
            {
                if (out.enabled && out.url.empty())
                    disable_mcp_server(out, entry_label, "'url' is missing");
            }
            else
            {
                if (out.enabled)
                {
                    disable_mcp_server(out, entry_label,
                                       "unknown transport (want \"http\" or \"y\")");
                }
                out.enabled = false;
            }
        }

        void enforce_y_alert_session_isolation(McpConfig &mcp)
        {
            std::unordered_set<std::string> interactive_sessions;
            for (const auto &server : mcp.servers)
            {
                if (server.enabled && server.transport == "y")
                    interactive_sessions.insert(server.y_session_id);
            }

            std::unordered_set<std::string> alert_sessions;
            for (auto &server : mcp.servers)
            {
                if (!server.enabled || server.transport != "y" ||
                    !server.alert_pump)
                {
                    continue;
                }
                const bool overlaps_interactive =
                    interactive_sessions.contains(server.y_alert_session_id);
                const bool duplicate_alert =
                    !alert_sessions.insert(server.y_alert_session_id).second;
                if (overlaps_interactive || duplicate_alert)
                {
                    // Structural isolation is a correctness requirement: a parked
                    // long-poll may never share a serialized Y lane with interactive
                    // work or another alert pump.
                    disable_mcp_server(
                        server, server.y_server,
                        std::string("'y_alert_session_id' ") +
                            (overlaps_interactive
                                 ? "is also in use as an interactive 'y_session_id'"
                                 : "is already used by another alert pump") +
                            " — give each alert-enabled server its own paired Y "
                            "session");
                }
            }
        }

        void apply_agent_skill_overrides(const AgentSkillConfigOverrides &overrides,
                                         AgentSkillConfig &out)
        {
            if (overrides.enabled)
                out.enabled = *overrides.enabled;
            if (overrides.system_prompt)
                out.system_prompt = *overrides.system_prompt;
            if (overrides.max_tokens)
                out.max_tokens = *overrides.max_tokens;
            if (overrides.temperature)
                out.temperature = *overrides.temperature;
            if (overrides.history_turns)
                out.history_turns = *overrides.history_turns;
            if (overrides.max_iterations)
                out.max_iterations = *overrides.max_iterations;
            if (overrides.max_tool_result_chars)
                out.max_tool_result_chars = *overrides.max_tool_result_chars;
            if (overrides.empty_retry_nudge)
                out.empty_retry_nudge = *overrides.empty_retry_nudge;
        }

    } // namespace

    AgentSkillConfig BridgeConfig::mcp_skill_config(
        const std::string &name, const std::string &server_instructions) const
    {
        AgentSkillConfig out;
        // Nothing MCP-flavoured ships with the bridge: the server's initialize
        // `instructions` ARE the persona. The compiled generics below only catch
        // a server that sends none.
        out.system_prompt = kDefaultMcpSkillSystemPrompt;
        out.empty_retry_nudge = kDefaultMcpSkillEmptyRetryNudge;
        if (!server_instructions.empty())
        {
            out.system_prompt = server_instructions;
        }
        // Explicit skills.<name> knobs (config.json, then the prompts.json
        // overlay) still beat the server — the operator has the last word.
        const auto found = mcp_skill_overrides.find(name);
        if (found != mcp_skill_overrides.end())
        {
            apply_agent_skill_overrides(found->second, out);
        }
        return out;
    }

    namespace
    {
        // The per-user directory the bridge's files live in when nothing is
        // configured, joined with `file`; "" when there is no home directory.
        //   macOS    ~/Library/Application Support/com.ycomm.y-llm-bridge
        //   Linux    $XDG_CONFIG_HOME/y-llm-bridge, else ~/.config/y-llm-bridge
        //   Windows  %LOCALAPPDATA%\Y-agent\y-llm-bridge
        // (The Windows service is always given --config by its installer.)
        std::string in_default_config_dir(const char *file)
        {
#if defined(_WIN32)
            const std::string dir = agent::plugin::util::user_data_dir(
                {"y-llm-bridge", "com.ycomm.y-llm-bridge", "y-llm-bridge"});
            return dir.empty() ? std::string{} : dir + "\\" + file;
#elif defined(__APPLE__)
            if (const char *home = std::getenv("HOME"); home && *home)
            {
                return std::string(home) +
                       "/Library/Application Support/com.ycomm.y-llm-bridge/" + file;
            }
#else
            if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
            {
                return std::string(xdg) + "/y-llm-bridge/" + file;
            }
            if (const char *home = std::getenv("HOME"); home && *home)
            {
                return std::string(home) + "/.config/y-llm-bridge/" + file;
            }
#endif
            return {};
        }
    } // namespace

    std::string default_config_path()
    {
        return in_default_config_dir("config.json");
    }

    std::string default_prompts_path()
    {
        return in_default_config_dir("prompts.json");
    }

    std::string default_vault_tools_path()
    {
        return in_default_config_dir("vault_tools.json");
    }

    std::optional<BridgeConfig> load_config(const std::string &path,
                                            std::string *err)
    {
        std::ifstream f(path);
        if (!f.is_open())
        {
            if (err)
                *err = "cannot open " + path;
            return std::nullopt;
        }
        std::ostringstream oss;
        oss << f.rdbuf();
        const std::string raw = oss.str();

        json j;
        try
        {
            j = json::parse(raw);
        }
        catch (const std::exception &e)
        {
            if (err)
                *err = std::string("JSON parse error in ") + path + ": " + e.what();
            return std::nullopt;
        }

        BridgeConfig cfg;
        take_string(j, "id", cfg.id);
        take_string(j, "token", cfg.token);
        if (cfg.token.empty())
        {
            if (err)
                *err = path + ": 'token' is required (provision with `yagent plugin register`)";
            return std::nullopt;
        }
        if (j.contains("daemon_socket") && j["daemon_socket"].is_string())
        {
            const std::string s = j["daemon_socket"].get<std::string>();
            if (s != "auto")
                cfg.daemon_socket = s;
        }
        if (j.contains("logging") && j["logging"].is_object())
        {
            const auto &lg = j["logging"];
            take_string(lg, "level", cfg.log_level);
        }

        // "llm_server"; "llama_server" is its name from before the bridge
        // was renamed, still in older configs (and, until 2026-11, in the
        // shipped example), so it is read when "llm_server" is absent.
        const char *llm_key = j.contains("llm_server") ? "llm_server" : "llama_server";
        if (j.contains(llm_key) && j[llm_key].is_object())
        {
            const auto &ls = j[llm_key];
            take_string(ls, "base_url", cfg.llm_server.base_url);
            take_string(ls, "api_key", cfg.llm_server.api_key);
            take_string(ls, "default_model", cfg.llm_server.default_model);
            take_int(ls, "request_timeout_seconds",
                     cfg.llm_server.request_timeout_seconds);
            take_int(ls, "max_in_flight", cfg.llm_server.max_in_flight);
            take_string(ls, "reasoning_effort", cfg.llm_server.reasoning_effort);
        }

        if (j.contains("skills") && j["skills"].is_object())
        {
            const auto &sk = j["skills"];
            if (sk.contains("chat") && sk["chat"].is_object())
            {
                const auto &c = sk["chat"];
                take_bool(c, "enabled", cfg.chat.enabled);
                take_string(c, "system_prompt", cfg.chat.system_prompt);
                take_int(c, "max_tokens", cfg.chat.max_tokens);
                take_double(c, "temperature", cfg.chat.temperature);
                take_int(c, "history_turns", cfg.chat.history_turns);
            }
            if (sk.contains("summarize") && sk["summarize"].is_object())
            {
                const auto &s = sk["summarize"];
                take_bool(s, "enabled", cfg.summarize.enabled);
                take_string(s, "system_prompt", cfg.summarize.system_prompt);
                take_int(s, "max_tokens", cfg.summarize.max_tokens);
                take_double(s, "temperature", cfg.summarize.temperature);
                take_int(s, "inline_text_max_bytes", cfg.summarize.inline_text_max_bytes);
                take_int(s, "url_timeout_seconds", cfg.summarize.url_timeout_seconds);
                take_int(s, "url_max_body_bytes", cfg.summarize.url_max_body_bytes);
                take_int(s, "url_max_redirects", cfg.summarize.url_max_redirects);
                take_bool(s, "allow_private_hosts", cfg.summarize.allow_private_hosts);
                take_string(s, "user_agent", cfg.summarize.user_agent);
            }
            if (sk.contains("translate") && sk["translate"].is_object())
            {
                const auto &t = sk["translate"];
                take_bool(t, "enabled", cfg.translate.enabled);
                take_string(t, "system_prompt", cfg.translate.system_prompt);
                take_int(t, "max_tokens", cfg.translate.max_tokens);
                take_double(t, "temperature", cfg.translate.temperature);
            }
            // Accept both "code-review" (preferred, mirrors the slash command)
            // and "code_review" (JSON-friendly). The first match wins.
            const nlohmann::json *cr = nullptr;
            if (sk.contains("code-review") && sk["code-review"].is_object())
            {
                cr = &sk["code-review"];
            }
            else if (sk.contains("code_review") && sk["code_review"].is_object())
            {
                cr = &sk["code_review"];
            }
            if (cr)
            {
                take_bool(*cr, "enabled", cfg.code_review.enabled);
                take_string(*cr, "system_prompt", cfg.code_review.system_prompt);
                take_int(*cr, "max_tokens", cfg.code_review.max_tokens);
                take_double(*cr, "temperature", cfg.code_review.temperature);
            }
            if (sk.contains("agent") && sk["agent"].is_object())
            {
                const auto &a = sk["agent"];
                take_bool(a, "enabled", cfg.agent.enabled);
                take_string(a, "system_prompt", cfg.agent.system_prompt);
                take_int(a, "max_tokens", cfg.agent.max_tokens);
                take_double(a, "temperature", cfg.agent.temperature);
                take_int(a, "history_turns", cfg.agent.history_turns);
                take_int(a, "max_iterations", cfg.agent.max_iterations);
                take_int(a, "max_tool_result_chars",
                         cfg.agent.max_tool_result_chars);
            }
            // Every other object-shaped skills.<name> block is a potential MCP
            // server-specific override. The server name is learned only during
            // initialize, so retain these sparsely and resolve them at runtime.
            for (auto it = sk.begin(); it != sk.end(); ++it)
            {
                if (is_static_skill_config(it.key()) || !it.value().is_object())
                {
                    continue;
                }
                cfg.mcp_skill_overrides[it.key()] =
                    parse_agent_skill_overrides(it.value());
            }
        }

        // web_search is a top-level section (not under skills) because the
        // search backend is shared infrastructure — future skills beyond
        // /agent may want to reuse it.
        if (j.contains("web_search") && j["web_search"].is_object())
        {
            const auto &w = j["web_search"];
            take_bool(w, "enabled", cfg.web_search.enabled);
            take_string(w, "provider", cfg.web_search.provider);
            take_string(w, "base_url", cfg.web_search.base_url);
            take_string(w, "api_key", cfg.web_search.api_key);
            take_int(w, "max_results", cfg.web_search.max_results);
            take_int(w, "timeout_seconds", cfg.web_search.timeout_seconds);
            take_int(w, "max_body_bytes", cfg.web_search.max_body_bytes);
            take_bool(w, "allow_private_hosts", cfg.web_search.allow_private_hosts);
            take_string(w, "user_agent", cfg.web_search.user_agent);
        }

        // Analyst↔Vault wiring (top-level section, not under skills,
        // because the vault_ tools attach to the /agent skill on registration
        // but the session id and timing constants are not /agent-specific).
        if (j.contains("analyst") && j["analyst"].is_object())
        {
            const auto &a = j["analyst"];
            take_bool(a, "enabled", cfg.analyst.enabled);
            take_string(a, "vault_session_id", cfg.analyst.vault_session_id);
            {
                int n = static_cast<int>(cfg.analyst.default_ttl_seconds);
                take_int(a, "default_ttl_seconds", n);
                if (n > 0)
                    cfg.analyst.default_ttl_seconds =
                        static_cast<std::uint32_t>(n);
            }
            {
                int n = static_cast<int>(cfg.analyst.max_request_bytes);
                take_int(a, "max_request_bytes", n);
                if (n > 0)
                    cfg.analyst.max_request_bytes =
                        static_cast<std::size_t>(n);
            }
            take_string(a, "vault_tools_path", cfg.analyst.vault_tools_path);
            {
                // Clamp to [1, 8]: 8 is the receptacle's per-session lane queue
                // cap (kMaxPendingPerSessionLane) — envelopes beyond it get a
                // plain-text "too many pending" reply that no pending call can
                // match, so the caller would burn its full deadline for nothing.
                int n = static_cast<int>(cfg.analyst.max_inflight);
                take_int(a, "max_inflight", n);
                cfg.analyst.max_inflight =
                    static_cast<std::uint32_t>(std::clamp(n, 1, 8));
            }
            // Auto-disable if enabled=true but session id missing — saves the
            // operator from a silent 100% "request_too_large" / "not_bound"
            // failure mode after a typo.
            if (cfg.analyst.enabled && cfg.analyst.vault_session_id.empty())
            {
                cfg.analyst.enabled = false;
            }
        }

        // Multiple direct MCP services. Each healthy server becomes one dynamic
        // skill in the manager introduced by the next stage.
        if (j.contains("mcp") && j["mcp"].is_object())
        {
            const auto &mcp = j["mcp"];
            {
                int interval = static_cast<int>(cfg.mcp.health_interval_seconds);
                take_int(mcp, "health_interval_seconds", interval);
                if (interval > 0)
                {
                    cfg.mcp.health_interval_seconds =
                        static_cast<std::uint32_t>(interval);
                }
            }
            {
                int failures = static_cast<int>(cfg.mcp.health_failures);
                take_int(mcp, "health_failures", failures);
                if (failures > 0)
                {
                    cfg.mcp.health_failures =
                        static_cast<std::uint32_t>(failures);
                }
            }
            {
                // 0 is a legal value (disables tool-surface refresh), so accept any
                // non-negative override rather than gating on > 0.
                int refresh = static_cast<int>(cfg.mcp.refresh_interval_seconds);
                take_int(mcp, "refresh_interval_seconds", refresh);
                if (refresh >= 0)
                {
                    cfg.mcp.refresh_interval_seconds =
                        static_cast<std::uint32_t>(refresh);
                }
            }
            if (mcp.contains("servers") && mcp["servers"].is_array())
            {
                std::size_t index = 0;
                for (const auto &value : mcp["servers"])
                {
                    const std::string entry_label =
                        "mcp.servers[" + std::to_string(index++) + "]";
                    if (!value.is_object())
                        continue;
                    McpServerConfig server;
                    parse_mcp_server(value, server, entry_label);
                    cfg.mcp.servers.push_back(std::move(server));
                }
            }
        }

        // Backward compatibility: preserve an installed scalar netmcp block by
        // appending it after the new array. This is intentionally not deduplicated;
        // operators can see and remove the deprecated entry explicitly.
        if (j.contains("netmcp") && j["netmcp"].is_object())
        {
            McpServerConfig legacy;
            legacy.name_hint = "netmcp";
            parse_mcp_server(j["netmcp"], legacy, "netmcp");
            cfg.mcp.servers.push_back(std::move(legacy));
            LogLine() << "[bridge] config: 'netmcp' is deprecated; use "
                         "'mcp.servers' instead\n";
        }
        enforce_y_alert_session_isolation(cfg.mcp);

        return cfg;
    }

    bool load_prompts(const std::string &path,
                      BridgeConfig &cfg,
                      std::string *err)
    {
        if (path.empty())
        {
            return true; // caller opted out; nothing to do
        }
        std::ifstream f(path);
        if (!f.is_open())
        {
            // Missing file is intentional — operators can keep prompts
            // inline in the main config, or run with the compiled-in
            // defaults. Only IO errors on an existing file are fatal.
            return true;
        }
        std::ostringstream oss;
        oss << f.rdbuf();
        const std::string raw = oss.str();

        json j;
        try
        {
            j = json::parse(raw);
        }
        catch (const std::exception &e)
        {
            if (err)
                *err = std::string("JSON parse error in ") + path + ": " + e.what();
            return false;
        }

        if (!j.contains("skills") || !j["skills"].is_object())
        {
            // Empty or schemaless file is still a successful no-op so that
            // an operator can leave a stub `{}` lying around.
            return true;
        }
        const auto &sk = j["skills"];

        if (sk.contains("chat") && sk["chat"].is_object())
        {
            take_string(sk["chat"], "system_prompt", cfg.chat.system_prompt);
        }
        if (sk.contains("summarize") && sk["summarize"].is_object())
        {
            take_string(sk["summarize"], "system_prompt", cfg.summarize.system_prompt);
        }
        if (sk.contains("translate") && sk["translate"].is_object())
        {
            take_string(sk["translate"], "system_prompt", cfg.translate.system_prompt);
        }
        {
            // Accept "code-review" (preferred) or "code_review", matching
            // load_config's alias logic.
            const nlohmann::json *cr = nullptr;
            if (sk.contains("code-review") && sk["code-review"].is_object())
            {
                cr = &sk["code-review"];
            }
            else if (sk.contains("code_review") && sk["code_review"].is_object())
            {
                cr = &sk["code_review"];
            }
            if (cr)
            {
                take_string(*cr, "system_prompt", cfg.code_review.system_prompt);
            }
        }
        if (sk.contains("agent") && sk["agent"].is_object())
        {
            const auto &a = sk["agent"];
            take_string(a, "system_prompt", cfg.agent.system_prompt);
            take_string(a, "empty_retry_nudge", cfg.agent.empty_retry_nudge);
        }
        for (auto it = sk.begin(); it != sk.end(); ++it)
        {
            if (is_static_skill_config(it.key()) || !it.value().is_object())
            {
                continue;
            }
            auto &overrides = cfg.mcp_skill_overrides[it.key()];
            const auto parsed = parse_agent_skill_overrides(it.value());
            if (parsed.system_prompt)
                overrides.system_prompt = parsed.system_prompt;
            if (parsed.empty_retry_nudge)
                overrides.empty_retry_nudge = parsed.empty_retry_nudge;
        }

        return true;
    }
} // namespace y_llm_bridge
