// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 8 — config loader tests.
//
// Coverage:
//   * happy path: minimal config (id+token) parses correctly.
//   * missing token: load fails with a useful error.
//   * file not found: load fails.
//   * unknown keys: tolerated (forward-compat).
//   * daemon_socket = "auto" -> empty (signals "use PluginClient::default_socket()").
//   * daemon_socket explicit -> preserved verbatim.
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/config.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "test_support.h"

namespace fs = std::filesystem;

namespace
{

    std::string make_tempfile(const std::string &contents)
    {
        return test_support::write_tmp_file("y-llm-bridge-cfg-", contents);
    }

} // namespace

TEST_CASE("config: minimal id+token parses", "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "BASE64TOKEN"
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->id == "y-llm-bridge");
    REQUIRE(cfg->token == "BASE64TOKEN");
    REQUIRE(cfg->daemon_socket.empty());
    fs::remove(path);
}

TEST_CASE("config: llm_server sets the LLM endpoint; llama_server is its legacy name",
          "[config]")
{
    const auto current = make_tempfile(R"({
        "id": "y-llm-bridge", "token": "T",
        "llm_server": {"base_url": "http://10.0.0.1:9000", "default_model": "m1",
                       "api_key": "k1"}
    })");
    const auto legacy = make_tempfile(R"({
        "id": "y-llm-bridge", "token": "T",
        "llama_server": {"base_url": "http://10.0.0.2:9000", "default_model": "m2"}
    })");
    const auto both = make_tempfile(R"({
        "id": "y-llm-bridge", "token": "T",
        "llm_server":   {"base_url": "http://10.0.0.3:9000"},
        "llama_server": {"base_url": "http://10.0.0.4:9000"}
    })");
    std::string err;
    auto a = y_llm_bridge::load_config(current, &err);
    REQUIRE(a.has_value());
    REQUIRE(a->llm_server.base_url == "http://10.0.0.1:9000");
    REQUIRE(a->llm_server.default_model == "m1");
    REQUIRE(a->llm_server.api_key == "k1");
    auto b = y_llm_bridge::load_config(legacy, &err);
    REQUIRE(b.has_value());
    REQUIRE(b->llm_server.base_url == "http://10.0.0.2:9000");
    REQUIRE(b->llm_server.default_model == "m2");
    auto c = y_llm_bridge::load_config(both, &err);
    REQUIRE(c.has_value());
    REQUIRE(c->llm_server.base_url == "http://10.0.0.3:9000");
    fs::remove(current);
    fs::remove(legacy);
    fs::remove(both);
}

TEST_CASE("config: minimal config uses 8K output and 128 KiB tool-input budgets",
          "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "BASE64TOKEN"
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(y_llm_bridge::kDefaultResponseMaxTokens == 8 * 1024);
    REQUIRE(cfg->chat.max_tokens == y_llm_bridge::kDefaultResponseMaxTokens);
    REQUIRE(cfg->summarize.max_tokens == y_llm_bridge::kDefaultResponseMaxTokens);
    REQUIRE(cfg->translate.max_tokens == y_llm_bridge::kDefaultResponseMaxTokens);
    REQUIRE(cfg->code_review.max_tokens == y_llm_bridge::kDefaultResponseMaxTokens);
    REQUIRE(cfg->agent.max_tool_result_chars == 128 * 1024);
    REQUIRE(cfg->mcp_skill_config("netmon").max_tool_result_chars == 128 * 1024);
    fs::remove(path);
}

TEST_CASE("config: analyst max_inflight defaults to 1 and clamps to [1,8]",
          "[config][analyst]")
{
    {
        // Default: strict one-by-one Vault driving.
        const auto path = make_tempfile(R"({
            "id": "y-llm-bridge", "token": "T",
            "analyst": { "enabled": true, "vault_session_id":
                         "00112233445566778899aabbccddeeff" }
        })");
        std::string err;
        auto cfg = y_llm_bridge::load_config(path, &err);
        REQUIRE(cfg.has_value());
        REQUIRE(cfg->analyst.max_inflight == 1u);
        fs::remove(path);
    }
    {
        // Explicit value passes through.
        const auto path = make_tempfile(R"({
            "id": "y-llm-bridge", "token": "T",
            "analyst": { "enabled": true, "vault_session_id":
                         "00112233445566778899aabbccddeeff",
                         "max_inflight": 4 }
        })");
        std::string err;
        auto cfg = y_llm_bridge::load_config(path, &err);
        REQUIRE(cfg.has_value());
        REQUIRE(cfg->analyst.max_inflight == 4u);
        fs::remove(path);
    }
    {
        // Out-of-range values clamp: 0 → 1 (a 0-wide gate would deadlock),
        // 99 → 8 (the receptacle's per-session lane queue cap).
        const auto path_lo = make_tempfile(R"({
            "id": "y-llm-bridge", "token": "T",
            "analyst": { "enabled": true, "vault_session_id":
                         "00112233445566778899aabbccddeeff",
                         "max_inflight": 0 }
        })");
        const auto path_hi = make_tempfile(R"({
            "id": "y-llm-bridge", "token": "T",
            "analyst": { "enabled": true, "vault_session_id":
                         "00112233445566778899aabbccddeeff",
                         "max_inflight": 99 }
        })");
        std::string err;
        auto lo = y_llm_bridge::load_config(path_lo, &err);
        auto hi = y_llm_bridge::load_config(path_hi, &err);
        REQUIRE(lo.has_value());
        REQUIRE(hi.has_value());
        REQUIRE(lo->analyst.max_inflight == 1u);
        REQUIRE(hi->analyst.max_inflight == 8u);
        fs::remove(path_lo);
        fs::remove(path_hi);
    }
}

TEST_CASE("config: missing token fails with explanatory message", "[config]")
{
    const auto path = make_tempfile(R"({ "id": "y-llm-bridge" })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE_FALSE(cfg.has_value());
    REQUIRE(err.find("token") != std::string::npos);
    fs::remove(path);
}

TEST_CASE("config: nonexistent file fails", "[config]")
{
    std::string err;
    auto cfg = y_llm_bridge::load_config("/tmp/definitely-not-a-config-file-xyz", &err);
    REQUIRE_FALSE(cfg.has_value());
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("config: unknown keys are tolerated", "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "future_field": { "anything": 42 },
        "skills": { "chat": { "enabled": true } }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->id == "y-llm-bridge");
    REQUIRE(cfg->token == "T");
    fs::remove(path);
}

TEST_CASE("config: daemon_socket=\"auto\" yields empty path", "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "daemon_socket": "auto"
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->daemon_socket.empty());
    fs::remove(path);
}

TEST_CASE("config: daemon_socket explicit path is preserved", "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "daemon_socket": "/tmp/custom-socket.sock"
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->daemon_socket == "/tmp/custom-socket.sock");
    fs::remove(path);
}

TEST_CASE("config: MCP skills do not inherit the /agent crypto persona",
          "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T"
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->agent.enabled);
    REQUIRE(cfg->agent.system_prompt.find("Y Analyst") != std::string::npos);
    // With no server instructions and no skills.<name> block, a discovered
    // skill gets the generic tool-use default — never the crypto persona, and
    // never anything net_*-specific (that persona lives in the server).
    const auto mcp = cfg->mcp_skill_config("netmon");
    REQUIRE(mcp.enabled);
    REQUIRE(mcp.system_prompt != cfg->agent.system_prompt);
    REQUIRE(mcp.system_prompt.find("Y Analyst") == std::string::npos);
    REQUIRE(mcp.system_prompt.find("network monitor") == std::string::npos);
    fs::remove(path);
}

TEST_CASE("config: the removed skills.agent-mcp block is ignored",
          "[config]")
{
    // Installed configs may still carry the pre-multi-MCP fallback block; it
    // must neither affect discovered skills nor register as a server name.
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "skills": {
            "agent":     { "enabled": true,  "system_prompt": "AGENT_SYS",
                           "temperature": 0.3 },
            "agent-mcp": { "enabled": false, "system_prompt": "MCP_SYS",
                           "temperature": 0.9, "max_iterations": 7 }
        }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->agent.enabled);
    REQUIRE(cfg->agent.system_prompt == "AGENT_SYS");
    REQUIRE(cfg->mcp_skill_overrides.find("agent-mcp") ==
            cfg->mcp_skill_overrides.end());
    const auto mcp = cfg->mcp_skill_config("netmon");
    REQUIRE(mcp.enabled);
    REQUIRE(mcp.system_prompt != "MCP_SYS");
    REQUIRE(mcp.temperature != 0.9);
    fs::remove(path);
}

TEST_CASE("config: mcp.servers parses multiple services and health policy",
          "[config][mcp]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "mcp": {
            "health_interval_seconds": 7,
            "health_failures": 4,
            "refresh_interval_seconds": 45,
            "servers": [
                {
                    "enabled": true,
                    "name_hint": "netmon",
                    "url": "http://127.0.0.1:8090/mcp",
                    "timeout_seconds": 12,
                    "tool_timeout_seconds": 601,
                    "alert_pump": true,
                    "alert_wait_tool": "net_wait_alert"
                },
                {
                    "enabled": true,
                    "name_hint": "ynews",
                    "url": "http://127.0.0.1:8091/mcp",
                    "timeout_secs": 9,
                    "alert_pump": false,
                    "alert_wait_tool": "news_wait_alert",
                    "alert_ack_tool": "news_ack_alert",
                    "alert_consumer_id": "ynews-primary",
                    "sampling": {
                        "enabled": true,
                        "prime_tool": "news_status",
                        "max_per_minute": 12,
                        "max_tokens": 256
                    }
                }
            ]
        }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->mcp.health_interval_seconds == 7);
    REQUIRE(cfg->mcp.health_failures == 4);
    REQUIRE(cfg->mcp.refresh_interval_seconds == 45);
    REQUIRE(cfg->mcp.servers.size() == 2);
    REQUIRE(cfg->mcp.servers[0].name_hint == "netmon");
    REQUIRE(cfg->mcp.servers[0].timeout_seconds == 12);
    REQUIRE(cfg->mcp.servers[0].tool_timeout_seconds == 601);
    REQUIRE(cfg->mcp.servers[0].alert_wait_tool == "net_wait_alert");
    REQUIRE_FALSE(cfg->mcp.servers[0].sampling.enabled);
    REQUIRE(cfg->mcp.servers[1].name_hint == "ynews");
    REQUIRE(cfg->mcp.servers[1].url == "http://127.0.0.1:8091/mcp");
    REQUIRE(cfg->mcp.servers[1].timeout_seconds == 9);
    REQUIRE(cfg->mcp.servers[1].tool_timeout_seconds == 10 * 60);
    REQUIRE_FALSE(cfg->mcp.servers[1].alert_pump);
    REQUIRE(cfg->mcp.servers[1].alert_wait_tool == "news_wait_alert");
    REQUIRE(cfg->mcp.servers[1].alert_ack_tool == "news_ack_alert");
    REQUIRE(cfg->mcp.servers[1].alert_consumer_id == "ynews-primary");
    REQUIRE(cfg->mcp.servers[1].sampling.enabled);
    REQUIRE(cfg->mcp.servers[1].sampling.prime_tool == "news_status");
    REQUIRE(cfg->mcp.servers[1].sampling.max_per_minute == 12);
    REQUIRE(cfg->mcp.servers[1].sampling.max_tokens == 256);
    fs::remove(path);
}

TEST_CASE("config: legacy netmcp appends after mcp.servers",
          "[config][mcp]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "mcp": {"servers": [
            {"enabled": true, "name_hint": "ynews",
             "url": "http://127.0.0.1:8091/mcp"}
        ]},
        "netmcp": {"enabled": true,
                    "url": "http://127.0.0.1:8090/mcp"}
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->mcp.servers.size() == 2);
    REQUIRE(cfg->mcp.servers[0].name_hint == "ynews");
    REQUIRE(cfg->mcp.servers[1].name_hint == "netmcp");
    REQUIRE(cfg->mcp.servers[1].url == "http://127.0.0.1:8090/mcp");
    REQUIRE(cfg->mcp.servers[1].timeout_seconds == 30);
    REQUIRE(cfg->mcp.servers[1].tool_timeout_seconds == 10 * 60);
    fs::remove(path);
}

TEST_CASE("config: per-name skills.<name> blocks override MCP skill defaults",
          "[config][mcp]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "skills": {
            "netmon": {"temperature": 0.1,
                     "max_tool_result_chars": 1234},
            "ynews": {"enabled": false,
                      "system_prompt": "NEWS_MCP"}
        }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());

    const auto netmon = cfg->mcp_skill_config("netmon");
    REQUIRE(netmon.enabled);
    REQUIRE(netmon.temperature == 0.1);
    REQUIRE(netmon.max_tool_result_chars == 1234);

    const auto ynews = cfg->mcp_skill_config("ynews");
    REQUIRE_FALSE(ynews.enabled);
    REQUIRE(ynews.system_prompt == "NEWS_MCP");

    // Unconfigured servers run entirely on compiled generics.
    const auto unknown = cfg->mcp_skill_config("future-server");
    REQUIRE(unknown.enabled);
    REQUIRE(unknown.system_prompt ==
            y_llm_bridge::kDefaultMcpSkillSystemPrompt);
    fs::remove(path);
}

TEST_CASE("config: MCP server instructions are the skill prompt unless a "
          "skills.<name> override exists",
          "[config][mcp]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "skills": {
            "ynews": {"system_prompt": "OPERATOR_PROMPT"}
        }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());

    // No per-name prompt → the server's own initialize instructions are the
    // system prompt.
    const auto netmon = cfg->mcp_skill_config("netmon", "SERVER_INSTRUCTIONS");
    REQUIRE(netmon.system_prompt == "SERVER_INSTRUCTIONS");

    // Explicit skills.<name>.system_prompt beats the server.
    const auto ynews = cfg->mcp_skill_config("ynews", "SERVER_INSTRUCTIONS");
    REQUIRE(ynews.system_prompt == "OPERATOR_PROMPT");

    // A server that omits instructions falls back to the compiled generic.
    const auto quiet = cfg->mcp_skill_config("netmon", "");
    REQUIRE(quiet.system_prompt ==
            y_llm_bridge::kDefaultMcpSkillSystemPrompt);
    fs::remove(path);
}

TEST_CASE("config: prompt sidecar overlays discovered MCP skill names",
          "[config][mcp][prompts]")
{
    const auto config_path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "skills": {
            "netmon": {"temperature": 0.1}
        }
    })");
    const auto prompts_path = make_tempfile(R"({
        "skills": {
            "netmon": {"system_prompt": "NETMON_PROMPT",
                     "empty_retry_nudge": "NETMON_RETRY"}
        }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(config_path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(y_llm_bridge::load_prompts(prompts_path, *cfg, &err));

    // The sidecar override beats even a server that sends instructions.
    const auto netmon = cfg->mcp_skill_config("netmon", "SERVER_INSTRUCTIONS");
    REQUIRE(netmon.system_prompt == "NETMON_PROMPT");
    REQUIRE(netmon.empty_retry_nudge == "NETMON_RETRY");
    REQUIRE(netmon.temperature == 0.1);
    // Un-overridden skills are untouched by the sidecar.
    const auto ynews = cfg->mcp_skill_config("ynews", "SERVER_INSTRUCTIONS");
    REQUIRE(ynews.system_prompt == "SERVER_INSTRUCTIONS");

    fs::remove(config_path);
    fs::remove(prompts_path);
}

TEST_CASE("config: legacy netmcp maps to an MCP server with alert defaults",
          "[config][mcp]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "netmcp": { "enabled": true, "url": "http://127.0.0.1:8090/mcp" }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->mcp.servers.size() == 1);
    const auto &server = cfg->mcp.servers[0];
    REQUIRE(server.enabled);
    REQUIRE(server.name_hint == "netmcp");
    REQUIRE(server.alert_severity_min.empty());
    REQUIRE(server.alert_persona.empty());
    REQUIRE(server.alert_wait_timeout_seconds == 30);
    REQUIRE(server.alert_call_timeout_seconds == 45);
    REQUIRE(server.alert_attach_charts);
    REQUIRE(server.alert_max_per_wake == 5);
    REQUIRE(server.alert_reconnect_backoff_seconds == 5);
    REQUIRE(server.alert_narration_max_tokens == 160);
    REQUIRE(server.alert_analysis);
    REQUIRE(server.alert_analysis_timeout_seconds == 15 * 60);
    fs::remove(path);
}

TEST_CASE("config: netmcp alert-pump knobs are parsed", "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "netmcp": {
            "enabled": true,
            "url": "http://127.0.0.1:8090/mcp",
            "alert_severity_min": "warning",
            "alert_persona": "You are Test-Monitor.",
            "alert_wait_timeout_seconds": 20,
            "alert_call_timeout_seconds": 40,
            "alert_attach_charts": false,
            "alert_max_per_wake": 3,
            "alert_reconnect_backoff_seconds": 8,
            "alert_narration_max_tokens": 96,
            "alert_analysis": false,
            "alert_analysis_timeout_seconds": 300
        }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    const auto &server = cfg->mcp.servers.at(0);
    REQUIRE(server.alert_severity_min == "warning");
    REQUIRE(server.alert_persona == "You are Test-Monitor.");
    REQUIRE(server.alert_wait_timeout_seconds == 20);
    REQUIRE(server.alert_call_timeout_seconds == 40);
    REQUIRE_FALSE(server.alert_attach_charts);
    REQUIRE(server.alert_max_per_wake == 3);
    REQUIRE(server.alert_reconnect_backoff_seconds == 8);
    REQUIRE(server.alert_narration_max_tokens == 96);
    REQUIRE_FALSE(server.alert_analysis);
    REQUIRE(server.alert_analysis_timeout_seconds == 300);
    fs::remove(path);
}

TEST_CASE("config: netmcp alert_session_ids array is parsed", "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "netmcp": {
            "enabled": true,
            "url": "http://127.0.0.1:8090/mcp",
            "alert_session_ids": [
                "00112233445566778899aabbccddeeff",
                "ffeeddccbbaa99887766554433221100",
                "00112233445566778899aabbccddeeff"
            ]
        }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    // Duplicates collapse; order of first appearance is preserved.
    REQUIRE(cfg->mcp.servers.at(0).alert_session_ids ==
            std::vector<std::string>{"00112233445566778899aabbccddeeff",
                                     "ffeeddccbbaa99887766554433221100"});
    fs::remove(path);
}

TEST_CASE("config: legacy netmcp alert_session_id merges into the list",
          "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "netmcp": {
            "enabled": true,
            "url": "http://127.0.0.1:8090/mcp",
            "alert_session_ids": ["00112233445566778899aabbccddeeff"],
            "alert_session_id": "ffeeddccbbaa99887766554433221100"
        }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->mcp.servers.at(0).alert_session_ids ==
            std::vector<std::string>{"00112233445566778899aabbccddeeff",
                                     "ffeeddccbbaa99887766554433221100"});

    // Legacy scalar alone still works (upgrade path for existing configs).
    const auto path2 = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "netmcp": {
            "enabled": true,
            "url": "http://127.0.0.1:8090/mcp",
            "alert_session_id": "00112233445566778899aabbccddeeff"
        }
    })");
    auto cfg2 = y_llm_bridge::load_config(path2, &err);
    REQUIRE(cfg2.has_value());
    REQUIRE(cfg2->mcp.servers.at(0).alert_session_ids ==
            std::vector<std::string>{"00112233445566778899aabbccddeeff"});
    fs::remove(path);
    fs::remove(path2);
}

TEST_CASE("config: MCP Y transport requires its session and server selectors",
          "[config][mcp][y]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "mcp": {
            "servers": [
                {
                    "enabled": true,
                    "transport": "y",
                    "url": "http://must-be-ignored/mcp",
                    "y_session_id": "00112233445566778899aabbccddeeff",
                    "y_alert_session_id": "ffeeddccbbaa99887766554433221100",
                    "y_server": "netmon"
                },
                {
                    "enabled": true,
                    "transport": "y",
                    "alert_pump": false,
                    "y_server": "missing-session"
                },
                {
                    "enabled": true,
                    "transport": "bogus",
                    "url": "http://127.0.0.1/mcp"
                }
            ]
        }
    })");
    std::string error;
    auto config = y_llm_bridge::load_config(path, &error);
    REQUIRE(config.has_value());
    REQUIRE(config->mcp.servers.size() == 3);

    const auto &remote = config->mcp.servers[0];
    REQUIRE(remote.enabled);
    REQUIRE(remote.transport == "y");
    REQUIRE(remote.url.empty());
    REQUIRE(remote.name_hint == "netmon");
    REQUIRE(remote.y_session_id ==
            "00112233445566778899aabbccddeeff");
    REQUIRE(remote.y_alert_session_id ==
            "ffeeddccbbaa99887766554433221100");
    REQUIRE(remote.y_server == "netmon");
    REQUIRE_FALSE(config->mcp.servers[1].enabled);
    REQUIRE_FALSE(config->mcp.servers[2].enabled);
    fs::remove(path);
}

TEST_CASE("config: MCP HTTP transport remains the default", "[config][mcp]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "mcp": {
            "servers": [{
                "enabled": true,
                "alert_pump": false,
                "url": "http://127.0.0.1:8090/mcp"
            }]
        }
    })");
    std::string error;
    auto config = y_llm_bridge::load_config(path, &error);
    REQUIRE(config.has_value());
    REQUIRE(config->mcp.servers.at(0).enabled);
    REQUIRE(config->mcp.servers.at(0).transport == "http");
    REQUIRE(config->mcp.servers.at(0).url ==
            "http://127.0.0.1:8090/mcp");
    fs::remove(path);
}

TEST_CASE("config: remote alert sessions are structurally isolated",
          "[config][mcp][y][alerts]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "mcp": {
            "servers": [
                {
                    "enabled": true, "transport": "y", "y_server": "netmon",
                    "y_session_id": "00112233445566778899aabbccddeeff",
                    "y_alert_session_id": "11112222333344445555666677778888",
                    "alert_wait_timeout_seconds": 30,
                    "alert_call_timeout_seconds": 31
                },
                {
                    "enabled": true, "transport": "y", "y_server": "ynews",
                    "y_session_id": "22223333444455556666777788889999",
                    "y_alert_session_id": "11112222333344445555666677778888"
                },
                {
                    "enabled": true, "transport": "y", "y_server": "other",
                    "y_session_id": "3333444455556666777788889999aaaa",
                    "y_alert_session_id": "00112233445566778899aabbccddeeff"
                }
            ]
        }
    })");
    std::string error;
    auto config = y_llm_bridge::load_config(path, &error);
    REQUIRE(config.has_value());
    REQUIRE(config->mcp.servers.at(0).enabled);
    // Y transport: the reply crosses two polled relay hops, so the floor is
    // wait + 45s (a configured 31 is raised to 75), not the HTTP wait + 15.
    REQUIRE(config->mcp.servers.at(0).alert_call_timeout_seconds == 75);
    REQUIRE_FALSE(config->mcp.servers.at(1).enabled);
    REQUIRE_FALSE(config->mcp.servers.at(2).enabled);
    fs::remove(path);
}

TEST_CASE("config: alert call timeout slack is transport-aware",
          "[config][mcp][alerts]")
{
    // Same 30s upstream park, same too-small configured deadline: a local HTTP
    // long-poll only needs 15s of slack, a tunnelled one needs 45s.
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "mcp": {
            "servers": [
                {
                    "enabled": true, "transport": "http",
                    "url": "http://127.0.0.1:8090/mcp",
                    "alert_wait_timeout_seconds": 30,
                    "alert_call_timeout_seconds": 31
                },
                {
                    "enabled": true, "transport": "y", "y_server": "netmon",
                    "y_session_id": "00112233445566778899aabbccddeeff",
                    "y_alert_session_id": "11112222333344445555666677778888",
                    "alert_wait_timeout_seconds": 30,
                    "alert_call_timeout_seconds": 31
                }
            ]
        }
    })");
    std::string error;
    auto config = y_llm_bridge::load_config(path, &error);
    REQUIRE(config.has_value());
    REQUIRE(config->mcp.servers.at(0).alert_call_timeout_seconds == 45);
    REQUIRE(config->mcp.servers.at(1).alert_call_timeout_seconds == 75);
    // An operator who asks for MORE than the floor keeps their value.
    fs::remove(path);
}

TEST_CASE("config: logging.level is parsed", "[config]")
{
    const auto path = make_tempfile(R"({
        "id": "y-llm-bridge",
        "token": "T",
        "logging": { "level": "warn" }
    })");
    std::string err;
    auto cfg = y_llm_bridge::load_config(path, &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->log_level == "warn");
    fs::remove(path);
}
