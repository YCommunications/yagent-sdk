// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-agent-receptacle config loader. Mirrors the permissive-take pattern
// used by y-llm-bridge/src/config.cpp.
#include "y_agent_receptacle/config.h"
#include "y_agent_receptacle/handlers_dir.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace y_agent_receptacle
{
    namespace
    {
        using json = nlohmann::json;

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
        void take_string_array(const json &j, const char *key,
                               std::vector<std::string> &out)
        {
            if (!j.contains(key) || !j[key].is_array())
                return;
            out.clear();
            for (const auto &v : j[key])
            {
                if (v.is_string())
                    out.push_back(v.get<std::string>());
            }
        }

        bool valid_session_id(const std::string &value)
        {
            return value.size() == 32 &&
                   std::all_of(value.begin(), value.end(), [](unsigned char ch)
                               { return (ch >= '0' && ch <= '9') ||
                                        (ch >= 'a' && ch <= 'f'); });
        }
    } // namespace

    std::string default_config_path()
    {
#if defined(_WIN32)
        // %LOCALAPPDATA%\Y-agent\y-agent-receptacle\config.json
        const std::string dir = agent::plugin::util::user_data_dir(
            {"y-agent-receptacle", "com.ycomm.y-agent-receptacle", "y-agent-receptacle"});
        return dir.empty() ? std::string{} : dir + "\\config.json";
#elif defined(__APPLE__)
        if (const char *home = std::getenv("HOME"); home && *home)
        {
            return std::string(home) +
                   "/Library/Application Support/com.ycomm.y-agent-receptacle/config.json";
        }
#else
        if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        {
            return std::string(xdg) + "/y-agent-receptacle/config.json";
        }
        if (const char *home = std::getenv("HOME"); home && *home)
        {
            return std::string(home) + "/.config/y-agent-receptacle/config.json";
        }
#endif
        return {};
    }

    std::optional<ReceptacleConfig> load_config(const std::string &path,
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

        ReceptacleConfig cfg;
        take_string(j, "id", cfg.id);
        take_string(j, "token", cfg.token);
        if (cfg.token.empty())
        {
            if (err)
                *err = path + ": 'token' is required "
                              "(provision with `yagent plugin register`)";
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
            take_string(j["logging"], "level", cfg.log_level);
        }
        take_int(j, "lane_workers", cfg.lane_workers);
        if (cfg.lane_workers < 1)
            cfg.lane_workers = 1;

        if (j.contains("policy") && j["policy"].is_object())
        {
            const auto &p = j["policy"];
            take_string_array(p, "global_tool_ceiling",
                              cfg.policy.global_tool_ceiling);
            take_string_array(p, "always_require_approval",
                              cfg.policy.always_require_approval);
            int approval_ttl_s = 600;
            take_int(p, "approval_ttl_seconds", approval_ttl_s);
            if (approval_ttl_s > 0)
            {
                cfg.policy.approval_ttl = std::chrono::seconds(approval_ttl_s);
            }
            int max_pending = 256;
            take_int(p, "max_pending", max_pending);
            if (max_pending > 0)
            {
                cfg.policy.max_pending = static_cast<std::size_t>(max_pending);
            }
        }

        if (j.contains("capabilities") && j["capabilities"].is_object())
        {
            const auto &caps = j["capabilities"];
            if (caps.contains("echo") && caps["echo"].is_object())
            {
                take_bool(caps["echo"], "enabled", cfg.echo.enabled);
            }
            if (caps.contains("custom") && caps["custom"].is_object())
            {
                take_bool(caps["custom"], "enabled", cfg.custom.enabled);
            }
            // Universal watch/alert transport.
            if (caps.contains("alerts") && caps["alerts"].is_object())
            {
                const auto &a = caps["alerts"];
                take_bool(a, "enabled", cfg.alerts.enabled);
                take_string(a, "db_path", cfg.alerts.db_path);
                take_string(a, "evaluator_server", cfg.alerts.evaluator_server);
                take_string(a, "evaluator_tool", cfg.alerts.evaluator_tool);
                int eval_s = 30;
                take_int(a, "eval_interval_seconds", eval_s);
                if (eval_s > 0)
                    cfg.alerts.eval_interval = std::chrono::seconds(eval_s);
                int max_active = 32;
                take_int(a, "max_active_per_session", max_active);
                if (max_active > 0)
                {
                    cfg.alerts.max_active_per_session =
                        static_cast<std::size_t>(max_active);
                }
                int lb = 24;
                take_int(a, "eval_lookback_hours", lb);
                if (lb > 0)
                    cfg.alerts.eval_lookback_hours = lb;
                take_string(a, "eval_interval_bars", cfg.alerts.eval_interval_bars);
                // Forwarder-trust policy. Defaults to STRICT (false — see
                // AlertsConfig): a peer-supplied notify_session_id is honoured
                // only when the peer's device hash is in the allowlist below.
                // A single-operator Vault install, where the only peer IS
                // the Analyst bridge, sets this true instead of chasing the
                // bridge's device hash — that is what the vault installers'
                // --trust-all-forwarders writes.
                take_bool(a, "trust_all_forwarders",
                          cfg.alerts.trust_all_forwarders);
                // Allowlist consulted only when trust_all_forwarders=false.
                take_string_array(a, "trusted_forwarder_device_hashes",
                                  cfg.alerts.trusted_forwarder_device_hashes);
            }
            if (caps.contains("mcp.call") && caps["mcp.call"].is_object())
            {
                const auto &m = caps["mcp.call"];
                take_bool(m, "enabled", cfg.mcp.enabled);
                take_string(m, "default_server", cfg.mcp.default_server);
                take_bool(m, "enable_wrappers", cfg.mcp.enable_wrappers);

                int timeout_s = static_cast<int>(cfg.mcp.call_timeout.count());
                take_int(m, "call_timeout_seconds", timeout_s);
                if (timeout_s > 0)
                {
                    cfg.mcp.call_timeout = std::chrono::seconds(timeout_s);
                }
                int max_result = 0;
                take_int(m, "max_result_bytes", max_result);
                if (max_result > 0)
                {
                    cfg.mcp.max_result_bytes = static_cast<std::size_t>(max_result);
                }

                if (m.contains("servers") && m["servers"].is_array())
                {
                    for (const auto &s : m["servers"])
                    {
                        if (!s.is_object())
                            continue;
                        McpServerConfig sc;
                        take_string(s, "name", sc.name);
                        take_string(s, "transport", sc.transport);
                        take_string(s, "url", sc.url);
                        take_string_array(s, "command", sc.command);
                        // Optional inline env map: {"KEY":"VAL"} → ["KEY=VAL"].
                        // handlers.d manifests are the primary source; this is
                        // for hand-written config.json servers[].
                        if (s.contains("env") && s["env"].is_object())
                        {
                            for (auto it = s["env"].begin(); it != s["env"].end(); ++it)
                            {
                                if (!it.value().is_string())
                                    continue;
                                sc.env.push_back(it.key() + "=" +
                                                 it.value().get<std::string>());
                            }
                        }
                        take_string_array(s, "tool_allowlist", sc.tool_allowlist);
                        take_string_array(s, "tool_denylist", sc.tool_denylist);
                        if (s.contains("reverse_channel") &&
                            s["reverse_channel"].is_object())
                        {
                            const auto &reverse = s["reverse_channel"];
                            take_bool(reverse, "enabled",
                                      sc.reverse_channel.enabled);
                            take_string(reverse, "peer_session_id",
                                        sc.reverse_channel.peer_session_id);
                            int reverse_timeout =
                                static_cast<int>(
                                    std::chrono::duration_cast<
                                        std::chrono::seconds>(
                                        sc.reverse_channel.timeout)
                                        .count());
                            take_int(reverse, "timeout_seconds",
                                     reverse_timeout);
                            if (reverse_timeout > 0)
                            {
                                sc.reverse_channel.timeout =
                                    std::chrono::seconds(reverse_timeout);
                            }
                        }
                        if (sc.name.empty())
                        {
                            if (err)
                                *err = path + ": mcp.call server entry "
                                              "is missing a 'name'";
                            return std::nullopt;
                        }
                        if (sc.transport != "stdio" && sc.transport != "http")
                        {
                            if (err)
                                *err = path + ": mcp.call server '" + sc.name +
                                       "' has invalid transport '" +
                                       sc.transport + "' (want stdio|http)";
                            return std::nullopt;
                        }
                        if (sc.transport == "stdio" && sc.command.empty())
                        {
                            if (err)
                                *err = path + ": mcp.call stdio server '" +
                                       sc.name + "' needs a non-empty 'command'";
                            return std::nullopt;
                        }
                        if (sc.transport == "http" && sc.url.empty())
                        {
                            if (err)
                                *err = path + ": mcp.call http server '" +
                                       sc.name + "' needs a 'url'";
                            return std::nullopt;
                        }
                        if (sc.reverse_channel.enabled &&
                            (sc.transport != "http" ||
                             !valid_session_id(
                                 sc.reverse_channel.peer_session_id)))
                        {
                            if (err)
                            {
                                *err = path + ": mcp.call server '" + sc.name +
                                       "' reverse_channel requires http transport "
                                       "and peer_session_id";
                            }
                            return std::nullopt;
                        }
                        cfg.mcp.servers.push_back(std::move(sc));
                    }
                }

                // (Empty-servers + default-server checks deferred until AFTER
                //  handlers.d/ merging — a config can be wired entirely through
                //  drop-in manifests with no inline servers[]. Final pass below.)
            }
        }

        // ---- Top-level `handlers` block — per-manifest enable overrides ----
        // Optional. Missing entries fall back to the manifest's
        // enabled_by_default. We accept either {"enabled": bool} per name or a
        // bare bool (`"market": true`) as a convenience shorthand.
        if (j.contains("handlers") && j["handlers"].is_object())
        {
            for (auto it = j["handlers"].begin(); it != j["handlers"].end(); ++it)
            {
                HandlerOverride ov;
                if (it.value().is_boolean())
                {
                    ov.enabled_override = it.value().get<bool>() ? 1 : 0;
                }
                else if (it.value().is_object() &&
                         it.value().contains("enabled") &&
                         it.value()["enabled"].is_boolean())
                {
                    ov.enabled_override =
                        it.value()["enabled"].get<bool>() ? 1 : 0;
                }
                cfg.handler_overrides[it.key()] = ov;
            }
        }

        // ---- Top-level `allowed_passthrough_vars` — env names manifests may
        // template-expand via ${VAR}/${VAR:-default}. Overrides the built-in
        // defaults entirely (so operators can both add and remove names).
        if (j.contains("allowed_passthrough_vars") &&
            j["allowed_passthrough_vars"].is_array())
        {
            take_string_array(j, "allowed_passthrough_vars",
                              cfg.allowed_passthrough_vars);
        }

        // ---- handlers.d/ — drop-in MCP handler discovery ----
        // Walk <config-dir>/handlers.d/ alongside the config file we just
        // loaded. Manifest entries are *appended* to whatever `capabilities."mcp.call".servers[]`
        // already declared inline. Name collisions favour the manifest with a
        // warning. We only walk the directory if mcp is enabled (or could be
        // enabled by the manifests themselves).
        {
            const std::filesystem::path config_path(path);
            const std::filesystem::path handlers_d =
                config_path.parent_path() / "handlers.d";

            std::vector<std::string> warnings;
            std::string merge_err;
            if (!merge_handlers_d(handlers_d.string(),
                                  cfg.mcp,
                                  cfg.handler_overrides,
                                  cfg.allowed_passthrough_vars,
                                  &merge_err,
                                  &warnings))
            {
                if (err)
                    *err = merge_err;
                return std::nullopt;
            }
            for (const auto &w : warnings)
            {
                std::cerr << "y-agent-receptacle: " << w << "\n";
            }

            // If a drop-in manifest landed any server entries, surface mcp.call
            // as enabled even when config.json did not — drop-in semantics
            // imply "I want this capability live".
            if (!cfg.mcp.enabled && !cfg.mcp.servers.empty())
            {
                cfg.mcp.enabled = true;
            }
            if (cfg.mcp.default_server.empty() && !cfg.mcp.servers.empty())
            {
                cfg.mcp.default_server = cfg.mcp.servers.front().name;
            }
            // Final validation: a handler with no servers (after both inline
            // entries AND handlers.d/ manifests are merged) is useless. This
            // check moved here from the inline-parsing block so a config wired
            // entirely through handlers.d/ symlinks can load.
            if (cfg.mcp.enabled && cfg.mcp.servers.empty())
            {
                if (err)
                    *err = path + ": mcp.call is enabled but no servers "
                                  "are configured — capabilities.\"mcp.call\""
                                  ".servers[] is empty and " +
                           handlers_d.string() +
                           " contributed none (see the "
                           "'y-agent-receptacle:' warnings above for the "
                           "per-entry reason)";
                return std::nullopt;
            }
        }
        return cfg;
    }
} // namespace y_agent_receptacle
