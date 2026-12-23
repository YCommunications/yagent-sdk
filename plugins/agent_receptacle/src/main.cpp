// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-agent-receptacle entry point.
//
// Loads config → builds CapabilityRouter with the enabled handlers and a
// PolicyEngine → starts the PluginClient → waits for a stop request
// (SIGINT/SIGTERM; Ctrl+C or a service stop on Windows) → stops and exits.
// A reload request (SIGHUP; on Windows `sc control <service> paramchange`)
// re-reads the config in place.
//
// argv:  y-agent-receptacle [--config <path>] [--plugin-token <token>]
//                           [--service <name> | --log-dir <dir>]
// envs:  Y_AGENT_RECEPTACLE_CONFIG   (alternate config path)
//        Y_AGENT_RECEPTACLE_LOG_DIR  (--service only: where the logs go)
//
// Exit codes:
//   0  — clean shutdown
//   1  — config load failed
//   2  — PluginClient failed to start (rare)
//   64 — --service given, but the process was not started as that service
//   65 — --log-dir given, but the log files cannot be opened there
#include "y_agent_receptacle/alerts.h"
#include "y_agent_receptacle/capability_handler.h"
#include "y_agent_receptacle/config.h"
#include "y_agent_receptacle/mcp_handler.h"
#include "y_agent_receptacle/plugin_client.h"
#include "y_agent_receptacle/policy.h"
#include "y_agent_receptacle/router.h"
#include "y_agent_receptacle/reverse_channel.h"

#include "agent/plugin_proto.h"
#include "agent/plugin_util.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

namespace recept = y_agent_receptacle;
namespace util = agent::plugin::util;

namespace
{

    // True iff the receptacle-wide fields that require a process restart to
    // take effect changed between two loaded configs. Drives a one-line
    // warning so the operator knows their edit didn't fully apply via SIGHUP.
    bool restart_only_fields_changed(const recept::ReceptacleConfig &a,
                                     const recept::ReceptacleConfig &b)
    {
        if (a.id != b.id)
            return true;
        if (a.token != b.token)
            return true;
        if (a.daemon_socket != b.daemon_socket)
            return true;
        if (a.lane_workers != b.lane_workers)
            return true;
        if (a.echo.enabled != b.echo.enabled)
            return true;
        if (a.custom.enabled != b.custom.enabled)
            return true;
        if (a.mcp.enabled != b.mcp.enabled)
            return true;
        if (a.mcp.enable_wrappers != b.mcp.enable_wrappers)
            return true;
        if (a.alerts.enabled != b.alerts.enabled)
            return true;
        if (a.alerts.evaluator_server != b.alerts.evaluator_server)
            return true;
        if (a.alerts.evaluator_tool != b.alerts.evaluator_tool)
            return true;
        if (a.policy.always_require_approval != b.policy.always_require_approval)
            return true;
        if (a.policy.global_tool_ceiling != b.policy.global_tool_ceiling)
            return true;
        return false;
    }

    void print_usage(const char *prog)
    {
        std::cerr << "Usage: " << prog << " [--config <path>] [--plugin-token <token>]\n"
                  << "       [--service <name> | --log-dir <dir>]\n"
                  << "  --config <path>   Override the per-platform default config path.\n"
                  << "                    Default: " << recept::default_config_path() << "\n"
                  << "  --plugin-token <token>\n"
                  << "                    Override the plugin token from config for this run only.\n"
                  << "  --service <name>  Windows only: run as the service <name> under the Service\n"
                  << "                    Control Manager, logging to <name>.err.log / .out.log in\n"
                  << "                    $Y_AGENT_RECEPTACLE_LOG_DIR (default: logs\\ beside the\n"
                  << "                    config). Set by the installer; not for interactive use.\n"
                  << "  --log-dir <dir>   Append stderr / stdout to <dir>/y-agent-receptacle.err.log\n"
                  << "                    and .out.log - for a launcher that keeps neither (the\n"
                  << "                    Windows scheduled task the installer registers).\n"
                  << "  --version         Print the version and exit.\n"
                  << "  -h, --help        This help.\n";
    }

    int run_receptacle(std::string config_path, const std::string &plugin_token_override);
} // namespace

int main(int argc, char **argv)
{
    // A console shows the log's UTF-8 text as written (Windows: the console
    // code page; nothing to do elsewhere).
    util::prepare_terminal();

    std::string config_path;
    std::string plugin_token_override;
    std::string service_name;
    std::string log_dir;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        if ((a == "--config" || a == "-c") && i + 1 < argc)
        {
            config_path = argv[++i];
        }
        else if ((a == "--plugin-token" || a == "--plugin_token" || a == "-t") &&
                 i + 1 < argc)
        {
            plugin_token_override = argv[++i];
        }
        else if (a == "--service" && i + 1 < argc)
        {
            service_name = argv[++i];
        }
        else if (a == "--log-dir" && i + 1 < argc)
        {
            log_dir = argv[++i];
        }
        else if (a == "-h" || a == "--help")
        {
            print_usage(argv[0]);
            return 0;
        }
        else if (a == "--version")
        {
            std::cout << "y-agent-receptacle " << agent::plugin::kSdkVersion << "\n";
            return 0;
        }
        else
        {
            std::cerr << "unknown argument: " << a << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }
    if (!service_name.empty())
    {
        // Started by the Windows Service Control Manager, which discards
        // stderr and stdout: the log goes to files named like the ones the
        // systemd unit and the LaunchAgent write. (launchd and systemd run
        // the plain command instead.) The MCP servers' stderr follows, as
        // they inherit ours.
        const int rc = util::run_service(service_name, [&]
                                         {
            std::string log_dir;
            if (const char *env = std::getenv("Y_AGENT_RECEPTACLE_LOG_DIR"); env && *env)
                log_dir = env;
            else
            {
                const std::string cfg = !config_path.empty() ? config_path
                                                             : recept::default_config_path();
                log_dir = (std::filesystem::path(cfg).parent_path() / "logs").string();
            }
            (void)util::redirect_output_to_logs(log_dir, service_name);
            return run_receptacle(config_path, plugin_token_override); });
        if (rc < 0)
        {
            std::cerr << "[receptacle] --service " << service_name
                      << ": this process was not started by the Service Control "
                         "Manager. Start the service (sc start "
                      << service_name << "), or run without --service.\n";
            return 64;
        }
        return rc;
    }
    if (!log_dir.empty())
    {
        // A launcher that discards both streams (a Windows scheduled task):
        // the same files the service, the systemd unit and the LaunchAgent
        // produce. The MCP servers' stderr follows, as they inherit ours.
        std::string err;
        if (!util::redirect_output_to_logs(log_dir, "y-agent-receptacle", &err))
        {
            std::cerr << "[receptacle] --log-dir: " << err << "\n";
            return 65;
        }
    }
    return run_receptacle(config_path, plugin_token_override);
}

namespace
{
int run_receptacle(std::string config_path, const std::string &plugin_token_override)
{
    util::stamp_log_lines("y-agent-receptacle");
    if (config_path.empty())
    {
        if (const char *env = std::getenv("Y_AGENT_RECEPTACLE_CONFIG");
            env && *env)
        {
            config_path = env;
        }
    }
    if (config_path.empty())
        config_path = recept::default_config_path();

    std::string err;
    const auto cfg_opt = recept::load_config(config_path, &err);
    if (!cfg_opt)
    {
        std::cerr << "[receptacle] config load failed: " << err << "\n";
        return 1;
    }
    const auto &cfg = *cfg_opt;

    recept::PolicyEngine::Config pcfg;
    pcfg.always_require_approval = cfg.policy.always_require_approval;
    // custom.watch ALWAYS goes through the approval round-trip,
    // regardless of operator config. It is treated as a
    // privileged write surface; we don't let an operator accidentally
    // disable approval for it. The handler then ALSO checks
    // payload.confirm_token == envelope.reply_to so the LLM cannot bypass
    // the schema's "required" marker.
    if (cfg.alerts.enabled)
    {
        bool has_custom_watch = false;
        for (const auto &c : pcfg.always_require_approval)
        {
            if (c == "custom.watch")
            {
                has_custom_watch = true;
                break;
            }
        }
        if (!has_custom_watch)
            pcfg.always_require_approval.push_back("custom.watch");
    }
    pcfg.approval_ttl = cfg.policy.approval_ttl;
    pcfg.max_pending = cfg.policy.max_pending;
    auto engine = std::make_shared<recept::PolicyEngine>(std::move(pcfg));

    recept::CapabilityRouter::Config rcfg;
    rcfg.global_tool_ceiling = cfg.policy.global_tool_ceiling;
    rcfg.policy_engine = engine;
    auto router = std::make_shared<recept::CapabilityRouter>(std::move(rcfg));

    // Stop requests — SIGINT / SIGTERM on macOS and Linux; Ctrl+C, the
    // console closing and a service stop on Windows — set a flag the main
    // thread polls below; the C++ that shuts down runs on this thread, never
    // in a signal handler. Installed before any handler startup, as it also
    // ignores SIGPIPE, which must hold before anything writes to a child's
    // pipe or a socket (stdio MCP children restore the default after fork).
    util::install_stop_handlers();

    // Reload requests (P5) — SIGHUP; on Windows the service control
    // "parameters changed" (`sc control <name> paramchange`). Re-reads
    // config.json + handlers.d/ and diffs the mcp.servers[] set against the
    // running one: adds/removes/restarts McpClients in place. Fields that
    // affect handler registration (echo/custom/alerts toggles, plugin token,
    // etc.) require a real restart — we warn the operator if they changed.
    util::install_reload_handler();

    if (cfg.echo.enabled)
    {
        router->register_handler(std::make_shared<recept::EchoHandler>());
    }
    if (cfg.custom.enabled)
    {
        // `custom` is a reference shim. Operators with real custom logic
        // should fork this main.cpp and register their own CustomHandler
        // — the receptacle does not load arbitrary code from config.
        router->register_handler(std::make_shared<recept::CustomHandler>(
            "custom",
            [](const recept::Envelope &, const recept::CallContext &)
            {
                return recept::make_json_result(
                    R"({"status":"ok","note":"custom handler stub — fork main.cpp to register real logic"})");
            },
            "Reference catch-all. Fork main.cpp to register your own."));
    }

    // mcp.call — the flagship handler. Builds one McpClient per configured
    // server, runs the initialize/tools/list handshake, and registers the
    // passthrough capability (+ optional /tools and /call wrappers).
    std::shared_ptr<recept::McpServerManager> mcp_mgr;
    if (cfg.mcp.enabled)
    {
        mcp_mgr = std::make_shared<recept::McpServerManager>(cfg.mcp);
        mcp_mgr->set_global_tool_ceiling(cfg.policy.global_tool_ceiling);
        std::vector<std::string> warnings;
        const std::size_t up = mcp_mgr->start_all(&warnings);
        std::cerr << "[receptacle] mcp.call: " << up << "/"
                  << mcp_mgr->server_names().size()
                  << " server(s) started\n";
        for (const auto &w : warnings)
        {
            std::cerr << "[receptacle] mcp.call server warning: " << w << "\n";
        }
        router->register_handler(
            std::make_shared<recept::McpCallHandler>(mcp_mgr));
        if (cfg.mcp.enable_wrappers)
        {
            router->register_handler(
                std::make_shared<recept::McpToolsHandler>(mcp_mgr));
            router->register_handler(
                std::make_shared<recept::McpCallToolHandler>(mcp_mgr));
        }
    }

    // Alerts/watches. SQLite-backed; evaluator thread polls
    // the configured market MCP server. Built after mcp_mgr so the
    // evaluator can reach the same servers the Analyst does. The push hook
    // is installed below, AFTER the PluginClient is constructed, then
    // evaluator->start() is called — see "alerts: starting evaluator" line.
    std::optional<recept::AlertsBundle> alerts;
    if (cfg.alerts.enabled)
    {
        if (!mcp_mgr)
        {
            std::cerr << "[receptacle] alerts: requires mcp.call to be enabled "
                      << "(needs a market server to fetch snapshots)\n";
        }
        else
        {
            std::string aerr;
            alerts = recept::build_alerts_bundle(cfg.alerts, mcp_mgr,
                                                 nullptr, &aerr);
            if (!alerts)
            {
                std::cerr << "[receptacle] alerts: build failed: " << aerr << "\n";
            }
            else
            {
                router->register_handler(alerts->watch_register);
                router->register_handler(alerts->watch_unregister);
                router->register_handler(alerts->watch_list);
                router->register_handler(alerts->alerts_drain);
                std::cerr << "[receptacle] alerts: custom.watch/unwatch/watches/alerts "
                          << "registered (evaluator pending push wiring)\n";
            }
        }
    }

    recept::PluginClient::Config client_cfg;
    client_cfg.socket_path = cfg.daemon_socket; // empty → default
    client_cfg.plugin_id = cfg.id;
    client_cfg.plugin_token =
        plugin_token_override.empty() ? cfg.token : plugin_token_override;
    // Lane width: how many envelopes on ONE session may execute
    // concurrently. 1 (default) keeps the historical strictly-serial
    // behaviour; the Vault raises it via config.json "lane_workers" so
    // parallel Analyst tool calls don't head-of-line block behind a slow
    // mcp.call. Advertise at least as many in-flight slots to the daemon
    // so it will actually hand us that much concurrent work (the daemon
    // clamps unadvertised plugins to 8).
    client_cfg.lane_workers = static_cast<std::size_t>(cfg.lane_workers);
    client_cfg.capabilities.max_in_flight =
        std::max<std::uint32_t>(4u, static_cast<std::uint32_t>(cfg.lane_workers));

    auto client = std::make_unique<recept::PluginClient>(
        std::move(client_cfg), router);

    // Audit sink — wire after PluginClient exists so the lambda captures
    // a stable pointer. The router writes one AuditRecord per dispatch
    // outcome; PluginClient turns each into a plugin Event frame so the
    // daemon records audit lines in its per-session event log.
    {
        auto *client_ptr = client.get();
        router->set_audit([client_ptr](const recept::AuditRecord &rec)
                          { client_ptr->emit_audit_event(rec); });
    }

    // Reverse MCP reply correlation runs before per-session lane enqueueing;
    // otherwise lane_workers=1 can deadlock while the original mcp.call is
    // waiting for the server's sampling response.
    if (mcp_mgr)
    {
        const auto reverse = mcp_mgr->reverse_channel();
        auto *client_ptr = client.get();
        reverse->set_transport(
            [client_ptr](const std::string &session_id,
                         const std::string &wire,
                         const std::string &message_id,
                         std::chrono::milliseconds timeout,
                         std::string *send_error)
            {
                const auto result = client_ptr->send_text(
                    session_id, wire, message_id, timeout,
                    recept::envelope_relay_expiry());
                if (!result.ok && send_error)
                    *send_error = result.error;
                return result.ok;
            },
            [client_ptr](const recept::AuditRecord &record)
            {
                client_ptr->emit_audit_event(record);
            });
        client->set_pre_lane_deliver_hook(
            [reverse](const agent::plugin::DeliverEvent &deliver)
            {
                return reverse->handle_reply(deliver.session_id,
                                             deliver.text);
            });
        mcp_mgr->enable_reverse_channels();
    }

    // Alerts push wiring. With Kind::SendText (0x22) the
    // receptacle CAN initiate outbound on a paired session, so a fired
    // alert reaches the peer immediately instead of waiting for the
    // Analyst to call /custom.alerts. The alert is still persisted in
    // SQLite first (in_alert before push) so a failed push or a
    // disconnected daemon doesn't lose the alert — the next /custom.alerts
    // drain will still pick it up.
    if (alerts)
    {
        auto *client_ptr = client.get();
        alerts->evaluator->set_push(
            [client_ptr](const std::string &session_id,
                         const std::vector<std::uint8_t> &payload_bytes) -> bool
            {
                if (!client_ptr)
                    return false;
                std::string text(payload_bytes.begin(), payload_bytes.end());
                auto r = client_ptr->send_text(
                    session_id, std::move(text), {},
                    std::chrono::seconds(30),
                    recept::envelope_relay_expiry());
                if (!r.ok)
                {
                    std::cerr << "[receptacle/alerts] push failed: "
                              << (r.error.empty() ? "<no-error>" : r.error)
                              << " (session="
                              << session_id.substr(0, 8) << "...)\n";
                }
                return r.ok;
            });
        // NOTE: evaluator->start() is deliberately deferred until AFTER
        // client->start() below. Starting it here would let the first eval
        // tick fire an alert and call send_text() before the PluginClient
        // has connected/registered — the push would return "connection_lost"
        // (the alert is still persisted, so it's only a delayed first push,
        // but starting after the connection exists avoids the wasted attempt
        // and the misleading error line in the log).
    }

    if (!client->start())
    {
        std::cerr << "[receptacle] PluginClient::start() returned false\n";
        return 2;
    }
    std::cerr << "[receptacle] started; plugin_id=" << cfg.id
              << "  socket="
              << (cfg.daemon_socket.empty()
                      ? recept::PluginClient::default_socket()
                      : cfg.daemon_socket)
              << "  lane_workers=" << cfg.lane_workers
              << "  capabilities=";
    {
        bool first = true;
        for (const auto &c : router->capabilities())
        {
            if (!first)
                std::cerr << ",";
            first = false;
            std::cerr << c;
        }
    }
    std::cerr << "\n";

    // Start the alerts evaluator now that the PluginClient is
    // connected/registered, so the first eval tick's push has a live daemon
    // connection to ride (see the deferral note where set_push is wired).
    if (alerts && alerts->evaluator)
    {
        alerts->evaluator->start();
        std::cerr << "[receptacle] alerts: evaluator started; tick="
                  << cfg.alerts.eval_interval.count()
                  << "s; push=SendText\n";
    }

    // Snapshot the loaded config so SIGHUP can diff against it for the
    // "non-MCP fields changed" warning.
    recept::ReceptacleConfig current_cfg = cfg;
    while (!util::wait_for_stop(std::chrono::milliseconds(250)))
    {
        // Reload path.
        if (util::take_reload_request())
        {
            std::cerr << "[receptacle] reload requested — reloading config from "
                      << config_path << "\n";
            std::string rerr;
            auto new_cfg_opt = recept::load_config(config_path, &rerr);
            if (!new_cfg_opt)
            {
                std::cerr << "[receptacle] reload aborted: config load failed: "
                          << rerr << "\n";
                continue;
            }
            if (mcp_mgr)
            {
                mcp_mgr->set_global_tool_ceiling(
                    new_cfg_opt->policy.global_tool_ceiling);
                const recept::McpReloadReport rep =
                    mcp_mgr->reload(new_cfg_opt->mcp);
                auto print_list = [&](const char *label,
                                      const std::vector<std::string> &v)
                {
                    if (v.empty())
                        return;
                    std::cerr << "[receptacle] reload " << label << ":";
                    for (const auto &n : v)
                        std::cerr << " " << n;
                    std::cerr << "\n";
                };
                print_list("added", rep.added);
                print_list("removed", rep.removed);
                print_list("restarted", rep.restarted);
                print_list("updated", rep.updated);
                print_list("unchanged", rep.unchanged);
                for (const auto &w : rep.warnings)
                {
                    std::cerr << "[receptacle] reload warning: " << w << "\n";
                }
            }
            else if (new_cfg_opt->mcp.enabled)
            {
                std::cerr << "[receptacle] reload: mcp.call was disabled at "
                             "startup; turning it on requires a restart\n";
            }
            if (restart_only_fields_changed(current_cfg, *new_cfg_opt))
            {
                std::cerr << "[receptacle] reload note: one or more "
                             "non-MCP fields changed (echo/custom/alerts/"
                             "policy/token/etc.). Restart the receptacle "
                             "for those to take effect.\n";
            }
            current_cfg = std::move(*new_cfg_opt);
            std::cerr << "[receptacle] reload complete\n";
        }
    }
    std::cerr << "[receptacle] shutdown signal received; stopping\n";
    client->stop();
    if (alerts && alerts->evaluator)
        alerts->evaluator->stop();
    if (mcp_mgr)
        mcp_mgr->shutdown_all();
    return 0;
}
} // namespace
