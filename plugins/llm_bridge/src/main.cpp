// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-llm-bridge entry point.
//
// Scope: load config → start PluginClient with all
// four skills (/chat, /summarize, /translate, /code-review) backed by
// a shared LlmClient + per-session ConversationStore (chat only) +
// shared UrlFetcher (summarize only) → wait for SIGINT/SIGTERM →
// stop and exit.
//
// Argv:
//   y-llm-bridge [--config <path>] [--plugin-token <token>] [--service <name>]
//
// Exit codes:
//   0  — clean shutdown after a stop request (SIGINT/SIGTERM; Ctrl+C or a
//        service stop on Windows)
//   1  — config load failed
//   2  — client failed to start (rare; only if start() is called twice)
//   64 — --service given, but the process was not started as that service
#include "agent/plugin_proto.h"
#include "y_llm_bridge/agent_tool.h"
#include "y_llm_bridge/config.h"
#include "y_llm_bridge/conversation_store.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/log_line.h"
#include "y_llm_bridge/mcp_skill_manager.h"
#include "y_llm_bridge/plugin_client.h"
#include "y_llm_bridge/skill_agent.h"
#include "y_llm_bridge/skill_chat.h"
#include "y_llm_bridge/skill_clear.h"
#include "y_llm_bridge/skill_code_review.h"
#include "y_llm_bridge/skill_summarize.h"
#include "y_llm_bridge/skill_translate.h"
#include "y_llm_bridge/url_fetcher.h"
#include "y_llm_bridge/vault_client.h"
#include "y_llm_bridge/vault_tool.h"
#include "y_llm_bridge/web_search.h"
#include "y_llm_bridge/y_sampling_responder.h"

#include "agent/plugin_util.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using y_llm_bridge::LogLine;

namespace
{

    void print_usage(const char *prog)
    {
        LogLine() << "Usage: " << prog
                  << " [--config <path>] [--prompts <path>] [--plugin-token <token>]\n"
                  << "  --config <path>   Override the per-platform default config path.\n"
                  << "                    Default: " << y_llm_bridge::default_config_path() << "\n"
                  << "  --prompts <path>  Override the per-platform default prompts.json path.\n"
                  << "                    Default: " << y_llm_bridge::default_prompts_path() << "\n"
                  << "                    Missing file is OK — falls back to inline config /\n"
                  << "                    compiled defaults. Editable without rebuilding.\n"
                  << "  --vault-tools <path>\n"
                  << "                    Override the per-platform default vault_tools.json path.\n"
                  << "                    Default: " << y_llm_bridge::default_vault_tools_path() << "\n"
                  << "                    Missing file is OK — falls back to the compiled-in\n"
                  << "                    (crypto) Vault tool catalogue. Point it at another\n"
                  << "                    catalogue to change the tools — no rebuild needed.\n"
                  << "  --plugin-token <token>\n"
                  << "                    Override the plugin token from config for this run only.\n"
                  << "  --service <name>  Windows only: run as the service <name> under the Service\n"
                  << "                    Control Manager, logging to <name>.err.log / .out.log in\n"
                  << "                    $Y_LLM_BRIDGE_LOG_DIR (default: logs\\ beside the config).\n"
                  << "                    Set by the installer; not for interactive use.\n"
                  << "  --version         Print the version and exit.\n"
                  << "  -h, --help        This help.\n";
    }

    int run_bridge(std::string config_path, std::string prompts_path,
                   const std::string &vault_tools_path,
                   const std::string &plugin_token_override);

} // namespace

int main(int argc, char **argv)
{
    // A console shows the log's UTF-8 text as written (Windows: the console
    // code page; nothing to do elsewhere).
    agent::plugin::util::prepare_terminal();

    std::string config_path;
    std::string prompts_path;
    std::string vault_tools_path;
    std::string plugin_token_override;
    std::string service_name;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        if ((a == "--config" || a == "-c") && i + 1 < argc)
        {
            config_path = argv[++i];
        }
        else if ((a == "--prompts" || a == "--prompts-file") && i + 1 < argc)
        {
            prompts_path = argv[++i];
        }
        else if ((a == "--vault-tools" || a == "--vault-tools-file") &&
                 i + 1 < argc)
        {
            vault_tools_path = argv[++i];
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
        else if (a == "-h" || a == "--help")
        {
            print_usage(argv[0]);
            return 0;
        }
        else if (a == "--version")
        {
            std::cout << "y-llm-bridge " << agent::plugin::kSdkVersion << "\n";
            return 0;
        }
        else
        {
            LogLine() << "unknown argument: " << a << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }
    if (!service_name.empty())
    {
        // Started by the Windows Service Control Manager, which discards
        // stderr and stdout: the log goes to files named like the ones the
        // systemd unit and the LaunchAgent write. (launchd and systemd run
        // the plain command instead.)
        const int rc = agent::plugin::util::run_service(service_name, [&]
                                                        {
            std::string log_dir;
            if (const char *env = std::getenv("Y_LLM_BRIDGE_LOG_DIR"); env && *env)
                log_dir = env;
            else if (!config_path.empty())
                log_dir = (std::filesystem::path(config_path).parent_path() / "logs").string();
            else
                log_dir = (std::filesystem::path(y_llm_bridge::default_config_path())
                               .parent_path() / "logs").string();
            (void)agent::plugin::util::redirect_output_to_logs(log_dir, service_name);
            return run_bridge(config_path, prompts_path, vault_tools_path,
                              plugin_token_override); });
        if (rc < 0)
        {
            LogLine() << "[bridge] --service " << service_name
                      << ": this process was not started by the Service Control "
                         "Manager. Start the service (sc start "
                      << service_name << "), or run without --service.\n";
            return 64;
        }
        return rc;
    }
    return run_bridge(config_path, prompts_path, vault_tools_path,
                      plugin_token_override);
}

namespace
{

int run_bridge(std::string config_path, std::string prompts_path,
               const std::string &vault_tools_path,
               const std::string &plugin_token_override)
{
    agent::plugin::util::stamp_log_lines("y-llm-bridge");
    if (config_path.empty())
    {
        if (const char *env = std::getenv("Y_LLM_BRIDGE_CONFIG"); env && *env)
        {
            config_path = env;
        }
    }
    if (config_path.empty())
    {
        config_path = y_llm_bridge::default_config_path();
    }

    std::string err;
    auto cfg_opt = y_llm_bridge::load_config(config_path, &err);
    if (!cfg_opt)
    {
        LogLine() << "[bridge] config load failed: " << err << "\n";
        return 1;
    }

    // Side-car prompts.json — overlay AFTER the main config so an
    // operator can edit prompts without touching their working config.
    // Resolution order: --prompts flag > Y_LLM_BRIDGE_PROMPTS env >
    // platform default. Missing file is non-fatal (legacy installs that
    // keep prompts inline in config.json keep working unchanged).
    if (prompts_path.empty())
    {
        if (const char *env = std::getenv("Y_LLM_BRIDGE_PROMPTS"); env && *env)
        {
            prompts_path = env;
        }
    }
    if (prompts_path.empty())
    {
        prompts_path = y_llm_bridge::default_prompts_path();
    }
    {
        std::string perr;
        if (!y_llm_bridge::load_prompts(prompts_path, *cfg_opt, &perr))
        {
            LogLine() << "[bridge] prompts load failed: " << perr << "\n";
            return 1;
        }
        // Only log when we actually found and parsed a file (`load_prompts`
        // returns true silently when the file is missing). Cheap check:
        // does the path exist?
        if (!prompts_path.empty())
        {
            if (std::ifstream probe(prompts_path); probe.is_open())
            {
                LogLine() << "[bridge] prompts overlay applied from "
                          << prompts_path << "\n";
            }
        }
    }
    const auto &cfg = *cfg_opt;

    y_llm_bridge::PluginClient::Config client_cfg;
    client_cfg.socket_path = cfg.daemon_socket; // empty → PluginClient::default_socket()
    client_cfg.plugin_id = cfg.id;
    client_cfg.plugin_token =
        plugin_token_override.empty() ? cfg.token : plugin_token_override;
    std::vector<std::string> envelope_session_ids;
    auto add_envelope_session = [&](const std::string &session_id)
    {
        if (session_id.empty())
            return;
        if (std::find(envelope_session_ids.begin(),
                      envelope_session_ids.end(),
                      session_id) == envelope_session_ids.end())
        {
            envelope_session_ids.push_back(session_id);
        }
    };
    if (cfg.analyst.enabled)
    {
        add_envelope_session(cfg.analyst.vault_session_id);
    }
    for (const auto &server : cfg.mcp.servers)
    {
        if (!server.enabled || server.transport != "y")
            continue;
        add_envelope_session(server.y_session_id);
        add_envelope_session(server.y_alert_session_id);
    }
    if (!envelope_session_ids.empty())
    {
        client_cfg.detach_queued_deliver_replies = true;
        client_cfg.detached_reply_excluded_sessions = envelope_session_ids;
    }

    // Daemon-side in-flight budget. `llm_server.max_in_flight` sizes
    // concurrent LLM turns, and each of those turns holds its Deliver slot for
    // the WHOLE turn (the daemon releases it only when we reply). With Remote
    // MCP every tool call also comes back as an *inbound* Deliver on an
    // envelope session — plus reverse sampling requests — so sizing the budget
    // off the LLM knob alone would make those replies queue behind a running
    // turn and time out. Give each bound envelope session its own slot, plus
    // one spare for a reverse request overlapping a reply on the same session.
    // The daemon clamps the advertised value to [1, 64].
    const std::uint32_t llm_in_flight = static_cast<std::uint32_t>(
        cfg.llm_server.max_in_flight > 0 ? cfg.llm_server.max_in_flight : 1);
    const std::uint32_t envelope_headroom =
        envelope_session_ids.empty()
            ? 0u
            : static_cast<std::uint32_t>(envelope_session_ids.size()) + 1u;
    client_cfg.capabilities.max_in_flight =
        llm_in_flight + envelope_headroom;

    // Shared (not unique) so the VaultClient below can hold a co-owning
    // reference for its send_text path. main() still keeps the canonical
    // pointer for start/stop.
    auto client =
        std::make_shared<y_llm_bridge::PluginClient>(std::move(client_cfg));

    // Wire up skills. Every LLM-backed skill shares a single
    // LlmClient so connection state (libcurl handle reuse) is
    // amortised. UrlFetcher is built from SummarizeSkillConfig but is
    // also re-usable if a future skill ever needs to pull bytes off the
    // network.
    //
    // ConversationStore: /chat and /agent each get THEIR OWN store so
    // their histories never cross-pollinate on the same session_id.
    // Sharing would make the agent's tool-using turns (with citations
    // and tool-result echoes) bleed into /chat, and /chat's casual
    // turns into the agent — both system prompts assume the history is
    // their own. /summarize, /translate, /code-review are stateless
    // and need no store. Each store self-caps memory via its own
    // LRU + TTL.
    auto llm = std::make_shared<y_llm_bridge::LlmClient>(cfg.llm_server);
    auto chat_store = std::make_shared<y_llm_bridge::ConversationStore>();

    // Tracked so /clear can wipe every stateful skill's per-session
    // history in one shot. Populated alongside the per-skill add_skill
    // calls below.
    std::vector<std::shared_ptr<y_llm_bridge::ConversationStore>>
        clearable_stores;

    if (cfg.chat.enabled)
    {
        client->add_skill(std::make_shared<y_llm_bridge::SkillChat>(
            cfg.chat, llm, chat_store));
        clearable_stores.push_back(chat_store);
    }
    if (cfg.summarize.enabled)
    {
        y_llm_bridge::UrlFetcher::Config ufc;
        ufc.timeout_seconds = cfg.summarize.url_timeout_seconds;
        ufc.max_body_bytes = cfg.summarize.url_max_body_bytes;
        ufc.max_redirects = cfg.summarize.url_max_redirects;
        ufc.allow_private_hosts = cfg.summarize.allow_private_hosts;
        ufc.user_agent = cfg.summarize.user_agent;
        auto fetcher =
            std::make_shared<y_llm_bridge::UrlFetcher>(std::move(ufc));
        client->add_skill(std::make_shared<y_llm_bridge::SkillSummarize>(
            cfg.summarize, llm, fetcher));
    }
    if (cfg.translate.enabled)
    {
        client->add_skill(std::make_shared<y_llm_bridge::SkillTranslate>(
            cfg.translate, llm));
    }
    if (cfg.code_review.enabled)
    {
        client->add_skill(std::make_shared<y_llm_bridge::SkillCodeReview>(
            cfg.code_review, llm));
    }

    // Analyst layer. Built BEFORE /agent so its tools can be
    // appended to that skill's tool catalogue, and the deliver_hook is
    // installed before PluginClient::start() (start() spawns the worker
    // thread that consumes Delivers).
    std::shared_ptr<y_llm_bridge::VaultClient> vault_client;
    std::vector<std::shared_ptr<y_llm_bridge::AgentTool>> vault_tools;
    if (!envelope_session_ids.empty())
    {
        y_llm_bridge::VaultClient::Config vcc;
        // Only the Analyst layer owns a Vault session. Carrying a stale
        // `analyst.vault_session_id` over while `analyst.enabled` is false
        // (the documented Remote-MCP-only setup) would bind that session in
        // the VaultClient ctor and let the deliver hook swallow every turn
        // that lands on it, without it ever appearing in
        // envelope_session_ids / detached_reply_excluded_sessions.
        vcc.vault_session_id = cfg.analyst.enabled
                                   ? cfg.analyst.vault_session_id
                                   : std::string{};
        vcc.bound_session_ids = envelope_session_ids;
        vcc.default_ttl_seconds = cfg.analyst.default_ttl_seconds;
        vcc.max_request_bytes = cfg.analyst.max_request_bytes;
        vcc.max_inflight = cfg.analyst.max_inflight;
        // Watch→phone routes outlive this process (see VaultClient::Config).
        if (cfg.analyst.enabled && !config_path.empty())
        {
            vcc.routes_path =
                (std::filesystem::path(config_path).parent_path() /
                 "vault_watch_routes.json")
                    .string();
        }
        vault_client = std::make_shared<y_llm_bridge::VaultClient>(
            client, std::move(vcc));
        auto sampling_responder =
            std::make_shared<y_llm_bridge::YSamplingResponder>(
                llm, cfg.mcp);
        if (!sampling_responder->empty())
        {
            vault_client->set_sampling_responder(
                std::move(sampling_responder));
        }
        vault_client->wire_into(*client);
    }

    if (cfg.analyst.enabled)
    {
        // Tool catalogue source — the one per-pack switch. Precedence
        // (mirrors prompts.json): --vault-tools flag > Y_LLM_BRIDGE_VAULT_TOOLS
        // env > analyst.vault_tools_path in config.json > platform default
        // path. A present, well-formed side-car REPLACES the compiled-in
        // crypto catalogue; a missing file keeps default_vault_tool_specs().
        std::string vt_path = vault_tools_path;
        if (vt_path.empty())
        {
            if (const char *env = std::getenv("Y_LLM_BRIDGE_VAULT_TOOLS"); env && *env)
            {
                vt_path = env;
            }
        }
        if (vt_path.empty())
            vt_path = cfg.analyst.vault_tools_path;
        if (vt_path.empty())
            vt_path = y_llm_bridge::default_vault_tools_path();

        auto specs = y_llm_bridge::load_vault_tool_specs(vt_path);
        const bool from_sidecar = specs.has_value();
        for (auto &spec : specs.value_or(
                 y_llm_bridge::default_vault_tool_specs()))
        {
            vault_tools.push_back(std::make_shared<y_llm_bridge::VaultTool>(
                std::move(spec), vault_client));
        }
        LogLine() << "[bridge] analyst layer wired; vault_session="
                  << cfg.analyst.vault_session_id.substr(0, 8)
                  << "...  tools=" << vault_tools.size()
                  << "  max_inflight=" << cfg.analyst.max_inflight
                  << "  catalogue="
                  << (from_sidecar ? ("vault_tools.json (" + vt_path + ")")
                                   : std::string("compiled defaults"))
                  << "\n";
    }

    // Tools shared by all tool-using agents (/agent plus every dynamically
    // discovered MCP skill):
    // current_time, web_search (if a SearXNG backend is configured), and
    // web_fetch. They are constructed ONCE and shared (shared_ptr copy)
    // between the skills — the tool objects are already concurrency-safe
    // (a single skill invokes them from multiple session lanes at once), so
    // sharing across skills adds no new race. The domain catalogues stay
    // separate: vault_* -> /agent; MCP tools -> their discovered skill.
    std::vector<std::shared_ptr<y_llm_bridge::AgentTool>> common_tools;
    {
        const std::size_t tool_content_cap = static_cast<std::size_t>(
            std::max(512, cfg.agent.max_tool_result_chars));

        // current_time — stateless, no network, no config. Always on because
        // every agent benefits from anchoring "today" / "next week" to a real
        // date before searching.
        common_tools.push_back(
            std::make_shared<y_llm_bridge::CurrentTimeTool>());

        // web_search — only when a SearXNG backend is configured.
        if (cfg.web_search.enabled && !cfg.web_search.base_url.empty() &&
            cfg.web_search.provider == "searxng")
        {
            y_llm_bridge::SearxngProvider::Config sxc;
            sxc.base_url = cfg.web_search.base_url;
            sxc.user_agent = cfg.web_search.user_agent;
            sxc.timeout_seconds = cfg.web_search.timeout_seconds;
            sxc.max_body_bytes = cfg.web_search.max_body_bytes;
            sxc.allow_private_hosts = cfg.web_search.allow_private_hosts;
            auto provider = std::make_shared<y_llm_bridge::SearxngProvider>(
                std::move(sxc));
            common_tools.push_back(std::make_shared<y_llm_bridge::WebSearchTool>(
                provider, cfg.web_search.max_results, tool_content_cap));
        }
        else if (cfg.web_search.enabled)
        {
            LogLine() << "[bridge] web_search.enabled=true but provider='"
                      << cfg.web_search.provider << "' / base_url='"
                      << cfg.web_search.base_url
                      << "' is unsupported; skipping web_search\n";
        }

        // web_fetch — always available. Its UrlFetcher uses CONSERVATIVE
        // settings (no private hosts, smaller body cap) because the URL comes
        // from the model, not from a config file.
        {
            y_llm_bridge::UrlFetcher::Config ufc;
            ufc.timeout_seconds = 30;
            ufc.max_body_bytes = 1024 * 1024;
            ufc.max_redirects = 3;
            ufc.allow_private_hosts = false;
            ufc.user_agent = cfg.web_search.user_agent;
            auto fetcher = std::make_shared<y_llm_bridge::UrlFetcher>(
                std::move(ufc));
            common_tools.push_back(std::make_shared<y_llm_bridge::WebFetchTool>(
                fetcher, tool_content_cap));
        }
    }

    // /agent — the crypto analyst. Keeps the Vault vault_* catalogue (routed
    // over agent_receptacle) plus the shared web/time tools, and the compiled
    // crypto analyst persona. Unchanged from before EXCEPT that the net_*
    // tools no longer live here — they belong to dynamic MCP skills. This
    // preserves the mobile approve/unwatch flow, which hardcodes "/agent".
    if (cfg.agent.enabled)
    {
        std::vector<std::shared_ptr<y_llm_bridge::AgentTool>> agent_tools =
            common_tools; // shared_ptr copy — same underlying tool objects
        for (auto &vt : vault_tools)
            agent_tools.push_back(std::move(vt));
        vault_tools.clear();

        // Dedicated store — see the comment near chat_store.
        auto agent_store = std::make_shared<y_llm_bridge::ConversationStore>();
        client->add_skill(std::make_shared<y_llm_bridge::SkillAgent>(
            cfg.agent, llm, agent_store, std::move(agent_tools)));
        clearable_stores.push_back(agent_store);
    }
    else if (!vault_tools.empty())
    {
        LogLine() << "[bridge] analyst layer enabled but /agent skill is off — "
                     "Vault tools will not be reachable.\n";
    }

    // Every healthy configured MCP endpoint becomes /<serverInfo.name>. The
    // manager owns handshakes, heartbeat removal/re-add, per-name history, and
    // one dedicated alert-pump client per alert-enabled endpoint.
    y_llm_bridge::McpSkillManager::Options manager_options;
    manager_options.mcp = cfg.mcp;
    manager_options.skill_config = [&cfg](const std::string &name,
                                          const std::string &instructions)
    {
        return cfg.mcp_skill_config(name, instructions);
    };
    manager_options.llm = llm;
    manager_options.plugin = client;
    manager_options.envelope_transport = vault_client;
    manager_options.common_tools = common_tools;
    auto mcp_manager = std::make_shared<y_llm_bridge::McpSkillManager>(
        std::move(manager_options));

    // The peer daemon's "receptacle is not running" notice is as good as an
    // announce: act on it at once instead of waiting out health_failures ping
    // timeouts. The manager then reconnects on its fast backoff, so the skill
    // reappears within seconds of the Vault coming back.
    if (vault_client)
    {
        std::weak_ptr<y_llm_bridge::McpSkillManager> weak_manager = mcp_manager;
        vault_client->set_peer_down_handler(
            [weak_manager](const std::string &session_id)
            {
                if (auto manager = weak_manager.lock())
                    manager->mark_session_down(session_id);
            });
    }

    // /clear — always registered when at least one stateful skill is
    // wired. Cheap (no LLM call), so we don't bother with a config
    // flag. It is omitted only when no stateful static or MCP skill is wired.
    if (!clearable_stores.empty() || mcp_manager->server_count() > 0)
    {
        std::weak_ptr<y_llm_bridge::McpSkillManager> weak_manager = mcp_manager;
        client->add_skill(y_llm_bridge::SkillClear::with_store_provider(
            [static_stores = std::move(clearable_stores), weak_manager]
            {
                auto stores = static_stores;
                if (const auto manager = weak_manager.lock())
                {
                    auto dynamic = manager->clearable_stores();
                    stores.insert(stores.end(), dynamic.begin(), dynamic.end());
                }
                return stores;
            }));
    }

    // Stop requests — SIGINT / SIGTERM on macOS and Linux; Ctrl+C, the
    // console closing and a service stop on Windows — set a flag the main
    // thread polls below. The handler only sets that flag, so the C++ that
    // shuts down runs on this thread, never in a signal handler. Interrupted
    // system calls are restarted: the workers keep their reads, and the stop
    // reaches them through client->stop(). SIGPIPE is ignored as well — a
    // closed socket surfaces as a write error ("reconnect needed"), never as
    // a fatal signal.
    agent::plugin::util::install_stop_handlers(/*restart_syscalls=*/true);

    if (!client->start())
    {
        LogLine() << "[bridge] PluginClient::start() returned false\n";
        return 2;
    }
    LogLine() << "[bridge] started; plugin_id=" << cfg.id
              << "  socket=" << (cfg.daemon_socket.empty() ? y_llm_bridge::PluginClient::default_socket() : cfg.daemon_socket)
              << "  llm_server=" << cfg.llm_server.base_url
              << "  default_model=" << cfg.llm_server.default_model
              << "\n";

    if (mcp_manager->server_count() > 0 && !mcp_manager->start())
    {
        LogLine() << "[bridge] McpSkillManager::start() returned false\n";
    }

    while (!agent::plugin::util::wait_for_stop(std::chrono::seconds(1)))
    {
    }
    LogLine() << "[bridge] stop requested; stopping\n";
    mcp_manager->stop();
    client->stop();
    return 0;
}

} // namespace
