// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// E4 — config loader tests. Verifies missing-token error, defaults, and
// happy-path parse of a representative config file.
#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/config.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include "test_support.h"

namespace fs = std::filesystem;
namespace recept = y_agent_receptacle;

namespace
{

    fs::path make_tmp_config(const std::string &body)
    {
        auto p = fs::temp_directory_path() / fs::path(
                                                 "y-agent-receptacle-cfg-" + std::to_string(test_support::process_id()) + "-" +
                                                 std::to_string(reinterpret_cast<std::uintptr_t>(&body)) + ".json");
        std::ofstream f(p);
        f << body;
        return p;
    }

} // namespace

TEST_CASE("config load: missing file is reported", "[config][error]")
{
    std::string err;
    auto cfg = recept::load_config("/nonexistent/y-agent-receptacle.json", &err);
    REQUIRE_FALSE(cfg);
    REQUIRE(err.find("cannot open") != std::string::npos);
}

TEST_CASE("config load: missing token is rejected", "[config][error]")
{
    auto p = make_tmp_config(R"({ "id": "x" })");
    std::string err;
    auto cfg = recept::load_config(p.string(), &err);
    REQUIRE_FALSE(cfg);
    REQUIRE(err.find("token") != std::string::npos);
    fs::remove(p);
}

TEST_CASE("config load: parses full file with defaults intact",
          "[config][happy]")
{
    auto p = make_tmp_config(R"({
        "id": "y-agent-receptacle",
        "token": "abcdef==",
        "daemon_socket": "auto",
        "logging": { "level": "debug" },
        "policy": {
            "global_tool_ceiling": ["read_file", "search"],
            "always_require_approval": ["shell.request"],
            "approval_ttl_seconds": 120,
            "max_pending": 64
        },
        "capabilities": {
            "echo":   { "enabled": true },
            "custom": { "enabled": true }
        }
    })");
    std::string err;
    auto cfg = recept::load_config(p.string(), &err);
    REQUIRE(cfg);
    REQUIRE(cfg->id == "y-agent-receptacle");
    REQUIRE(cfg->token == "abcdef==");
    REQUIRE(cfg->daemon_socket.empty()); // "auto" → default
    REQUIRE(cfg->log_level == "debug");
    REQUIRE(cfg->policy.global_tool_ceiling ==
            std::vector<std::string>{"read_file", "search"});
    REQUIRE(cfg->policy.always_require_approval ==
            std::vector<std::string>{"shell.request"});
    REQUIRE(cfg->policy.approval_ttl == std::chrono::seconds(120));
    REQUIRE(cfg->policy.max_pending == 64u);
    REQUIRE(cfg->echo.enabled);
    REQUIRE(cfg->custom.enabled);
    fs::remove(p);
}

TEST_CASE("config load: minimal config takes defaults", "[config][defaults]")
{
    auto p = make_tmp_config(R"({ "token": "tok" })");
    std::string err;
    auto cfg = recept::load_config(p.string(), &err);
    REQUIRE(cfg);
    REQUIRE(cfg->id == "y-agent-receptacle");
    REQUIRE(cfg->echo.enabled);         // default on
    REQUIRE_FALSE(cfg->custom.enabled); // default off
    REQUIRE(cfg->lane_workers == 1);    // serial per session by default
    REQUIRE(cfg->mcp.call_timeout == std::chrono::minutes(10));
    fs::remove(p);
}

TEST_CASE("config load: parses HTTP MCP reverse channel",
          "[config][mcp][reverse]")
{
    auto p = make_tmp_config(R"({
        "token": "tok",
        "capabilities": {
            "mcp.call": {
                "enabled": true,
                "servers": [{
                    "name": "ynews",
                    "transport": "http",
                    "url": "http://127.0.0.1:8091/mcp",
                    "reverse_channel": {
                        "enabled": true,
                        "timeout_seconds": 75,
                        "peer_session_id": "00112233445566778899aabbccddeeff"
                    }
                }]
            }
        }
    })");
    std::string error;
    auto config = recept::load_config(p.string(), &error);
    REQUIRE(config);
    const auto &reverse =
        config->mcp.servers.at(0).reverse_channel;
    REQUIRE(reverse.enabled);
    REQUIRE(reverse.timeout == std::chrono::seconds(75));
    REQUIRE(reverse.peer_session_id ==
            "00112233445566778899aabbccddeeff");
    fs::remove(p);
}

TEST_CASE("config load: lane_workers is parsed and floored at 1",
          "[config][lane_workers]")
{
    {
        auto p = make_tmp_config(R"({ "token": "tok", "lane_workers": 4 })");
        std::string err;
        auto cfg = recept::load_config(p.string(), &err);
        REQUIRE(cfg);
        REQUIRE(cfg->lane_workers == 4);
        fs::remove(p);
    }
    {
        // 0 / negative would mean "no workers" — floored to the serial 1.
        auto p = make_tmp_config(R"({ "token": "tok", "lane_workers": 0 })");
        std::string err;
        auto cfg = recept::load_config(p.string(), &err);
        REQUIRE(cfg);
        REQUIRE(cfg->lane_workers == 1);
        fs::remove(p);
    }
}

TEST_CASE("config load: picks up handlers.d/ next to config.json",
          "[config][handlers_dir]")
{
    // Build a self-contained config dir: <tmp>/config.json + handlers.d/.
    const auto dir = fs::temp_directory_path() / fs::path(
                                                     "y-agent-receptacle-handlersd-" + std::to_string(test_support::process_id()) + "-" +
                                                     std::to_string(::rand()));
    fs::create_directories(dir / "handlers.d" / "market");
    {
        std::ofstream m(dir / "handlers.d" / "market" / "handler.json");
        m << R"({
            "manifest_version": 1,
            "name":             "market",
            "transport":        "stdio",
            "command":          { "argv": ["/usr/bin/true"] },
            "tool_allowlist":   ["snapshot"]
        })";
    }
    {
        std::ofstream c(dir / "config.json");
        c << R"({
            "token": "tok",
            "handlers": { "market": { "enabled": true } }
        })";
    }

    std::string err;
    auto cfg = recept::load_config((dir / "config.json").string(), &err);
    REQUIRE(cfg);
    REQUIRE(err.empty());
    // mcp.call gets auto-enabled when manifests land servers.
    REQUIRE(cfg->mcp.enabled);
    REQUIRE(cfg->mcp.servers.size() == 1);
    REQUIRE(cfg->mcp.servers.front().name == "market");
    // default_server defaults to the first server name.
    REQUIRE(cfg->mcp.default_server == "market");
    REQUIRE(cfg->handler_overrides.count("market") == 1);
    REQUIRE(cfg->handler_overrides["market"].enabled_override == 1);
    fs::remove_all(dir);
}

TEST_CASE("config load: handlers.d/ disabled via override is skipped",
          "[config][handlers_dir]")
{
    const auto dir = fs::temp_directory_path() / fs::path(
                                                     "y-agent-receptacle-handlersd-off-" +
                                                     std::to_string(test_support::process_id()) + "-" +
                                                     std::to_string(::rand()));
    fs::create_directories(dir / "handlers.d" / "news");
    {
        std::ofstream m(dir / "handlers.d" / "news" / "handler.json");
        m << R"({
            "manifest_version": 1, "name": "news", "transport": "stdio",
            "command": { "argv": ["/usr/bin/true"] }
        })";
    }
    {
        std::ofstream c(dir / "config.json");
        c << R"({ "token": "tok", "handlers": { "news": { "enabled": false } } })";
    }
    std::string err;
    auto cfg = recept::load_config((dir / "config.json").string(), &err);
    REQUIRE(cfg);
    REQUIRE(cfg->mcp.servers.empty());
    REQUIRE_FALSE(cfg->mcp.enabled); // no servers ⇒ stays off
    fs::remove_all(dir);
}
