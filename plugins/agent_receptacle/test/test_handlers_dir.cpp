// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// P1 — handlers.d/ loader. Verifies manifest discovery, template
// expansion (${HANDLER_DIR}, ${PYTHON}, ${VAR:-default}), per-handler
// enable overrides, env-passthrough allowlist enforcement, and
// inline/manifest name collisions.
#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/config.h"
#include "y_agent_receptacle/handlers_dir.h"

#include "agent/plugin_util.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include "test_support.h"

namespace fs = std::filesystem;
namespace recept = y_agent_receptacle;

namespace
{

    fs::path make_tmp_root(const char *tag)
    {
        auto p = fs::temp_directory_path() / fs::path(
                                                 std::string("y-agent-receptacle-handlers-") + tag + "-" +
                                                 std::to_string(test_support::process_id()) + "-" +
                                                 std::to_string(::rand()));
        fs::create_directories(p);
        return p;
    }

    void write_file(const fs::path &path, const std::string &body)
    {
        fs::create_directories(path.parent_path());
        std::ofstream f(path);
        f << body;
    }

} // namespace

TEST_CASE("handlers_dir: missing dir is a no-op", "[handlers_dir][nominal]")
{
    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    std::vector<std::string> warnings;
    REQUIRE(recept::merge_handlers_d("/nonexistent/handlers.d", mcp,
                                     overrides, allowed, &err, &warnings));
    REQUIRE(mcp.servers.empty());
    REQUIRE(err.empty());
}

TEST_CASE("handlers_dir: parses a minimal stdio manifest", "[handlers_dir][happy]")
{
    auto root = make_tmp_root("happy");
    auto handler_dir = root / "handlers.d" / "market";
    write_file(handler_dir / "handler.json", R"({
        "manifest_version": 1,
        "name": "market",
        "transport": "stdio",
        "command": { "argv": ["/usr/bin/true", "${HANDLER_DIR}/server.py"] },
        "tool_allowlist": ["snapshot"]
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err));
    REQUIRE(err.empty());
    REQUIRE(mcp.servers.size() == 1);
    REQUIRE(mcp.servers.front().name == "market");
    REQUIRE(mcp.servers.front().transport == "stdio");
    REQUIRE(mcp.servers.front().command.size() == 2);
    REQUIRE(mcp.servers.front().command[0] == "/usr/bin/true");
    // ${HANDLER_DIR} resolved to the canonical manifest dir.
    REQUIRE(mcp.servers.front().command[1].find("/server.py") !=
            std::string::npos);
    REQUIRE(mcp.servers.front().command[1].rfind(
                fs::canonical(handler_dir).string(), 0) == 0);
    REQUIRE(mcp.servers.front().tool_allowlist ==
            std::vector<std::string>{"snapshot"});
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: ${VAR:-default} falls back when env unset",
          "[handlers_dir][template]")
{
    auto root = make_tmp_root("default");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 1,
        "name": "fb",
        "transport": "stdio",
        "command": {
            "argv": ["/usr/bin/true"],
            "env":  { "MY_FLAG": "${TEST_VAR_THAT_DOES_NOT_EXIST:-default-val}" }
        }
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed; // empty — default OK
    std::string err;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err));
    REQUIRE(err.empty());
    REQUIRE(mcp.servers.size() == 1);
    REQUIRE(mcp.servers[0].env.size() == 1);
    REQUIRE(mcp.servers[0].env[0] == "MY_FLAG=default-val");
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: an unresolvable ${PYTHON} is a load error",
          "[handlers_dir][template]")
{
    // No venv and no interpreter on PATH: the handler must not load with an
    // empty argv[0] (it would only fail, obscurely, at first use).
    auto root = make_tmp_root("nopython");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 1,
        "name": "py",
        "transport": "stdio",
        "command": { "argv": ["${PYTHON}", "${HANDLER_DIR}/server.py"] }
    })");
    const char *old_path = std::getenv("PATH");
    const std::string saved = old_path ? old_path : "";
    const fs::path empty_bin = root / "empty-bin";
    fs::create_directories(empty_bin);
    REQUIRE(agent::plugin::util::set_env("PATH", empty_bin.string()));

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    const bool ok = recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                             overrides, allowed, &err);
    agent::plugin::util::set_env("PATH", saved);
    REQUIRE_FALSE(ok);
    REQUIRE(err.find("${PYTHON}") != std::string::npos);
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: unallowlisted env passthrough is rejected",
          "[handlers_dir][security]")
{
    auto root = make_tmp_root("denied");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 1,
        "name": "leak",
        "transport": "stdio",
        "command": {
            "argv":  ["/usr/bin/true"],
            "env":   { "X": "${HOME}" }
        }
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed; // HOME not allowed
    std::string err;
    REQUIRE_FALSE(recept::merge_handlers_d((root / "handlers.d").string(),
                                           mcp, overrides, allowed, &err));
    REQUIRE(err.find("HOME") != std::string::npos);
    REQUIRE(err.find("allowed_passthrough_vars") != std::string::npos);
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: enabled_by_default=false skips manifest",
          "[handlers_dir][enabled]")
{
    auto root = make_tmp_root("skipdef");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 1,
        "name": "off",
        "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] },
        "enabled_by_default": false
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    std::vector<std::string> warnings;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err, &warnings));
    REQUIRE(mcp.servers.empty());
    REQUIRE_FALSE(warnings.empty());
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: operator override re-enables a default-off manifest",
          "[handlers_dir][override]")
{
    auto root = make_tmp_root("ovr");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 1,
        "name": "off",
        "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] },
        "enabled_by_default": false
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    recept::HandlerOverride on;
    on.enabled_override = 1;
    overrides["off"] = on;
    std::vector<std::string> allowed;
    std::string err;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err));
    REQUIRE(mcp.servers.size() == 1);
    REQUIRE(mcp.servers.front().name == "off");
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: operator override disables an enabled-by-default manifest",
          "[handlers_dir][override]")
{
    auto root = make_tmp_root("disable");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 1,
        "name": "on",
        "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] }
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    recept::HandlerOverride off;
    off.enabled_override = 0;
    overrides["on"] = off;
    std::vector<std::string> allowed;
    std::string err;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err));
    REQUIRE(mcp.servers.empty());
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: rejects manifest_version != 1",
          "[handlers_dir][error]")
{
    auto root = make_tmp_root("badver");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 99,
        "name": "x",
        "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] }
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    REQUIRE_FALSE(recept::merge_handlers_d((root / "handlers.d").string(),
                                           mcp, overrides, allowed, &err));
    REQUIRE(err.find("manifest_version") != std::string::npos);
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: rejects stdio transport without command",
          "[handlers_dir][error]")
{
    auto root = make_tmp_root("nocmd");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 1,
        "name": "x",
        "transport": "stdio"
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    REQUIRE_FALSE(recept::merge_handlers_d((root / "handlers.d").string(),
                                           mcp, overrides, allowed, &err));
    REQUIRE(err.find("stdio") != std::string::npos);
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: rejects http transport without command or url",
          "[handlers_dir][error]")
{
    auto root = make_tmp_root("nourl");
    write_file(root / "handlers.d" / "h" / "handler.json", R"({
        "manifest_version": 1,
        "name": "x",
        "transport": "http"
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    REQUIRE_FALSE(recept::merge_handlers_d((root / "handlers.d").string(),
                                           mcp, overrides, allowed, &err));
    REQUIRE(err.find("http") != std::string::npos);
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: rejects duplicate names across two manifests",
          "[handlers_dir][error]")
{
    auto root = make_tmp_root("dup");
    write_file(root / "handlers.d" / "a" / "handler.json", R"({
        "manifest_version": 1, "name": "same", "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] }
    })");
    write_file(root / "handlers.d" / "b" / "handler.json", R"({
        "manifest_version": 1, "name": "same", "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] }
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    REQUIRE_FALSE(recept::merge_handlers_d((root / "handlers.d").string(),
                                           mcp, overrides, allowed, &err));
    REQUIRE(err.find("duplicate") != std::string::npos);
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: manifest overrides inline server with the same name",
          "[handlers_dir][collision]")
{
    auto root = make_tmp_root("collide");
    write_file(root / "handlers.d" / "market" / "handler.json", R"({
        "manifest_version": 1,
        "name": "market",
        "transport": "stdio",
        "command": { "argv": ["/usr/bin/true", "from-manifest"] }
    })");

    recept::McpConfig mcp;
    {
        recept::McpServerConfig inline_sc;
        inline_sc.name = "market";
        inline_sc.transport = "stdio";
        inline_sc.command = {"/usr/bin/true", "from-inline"};
        mcp.servers.push_back(inline_sc);
    }
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    std::vector<std::string> warnings;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err, &warnings));
    REQUIRE(mcp.servers.size() == 1);
    REQUIRE(mcp.servers.front().command.size() == 2);
    REQUIRE(mcp.servers.front().command[1] == "from-manifest");
    REQUIRE_FALSE(warnings.empty());
    fs::remove_all(root);
}

TEST_CASE("handlers_dir: skips hidden entries and dirs without handler.json",
          "[handlers_dir][nominal]")
{
    auto root = make_tmp_root("skip");
    // Hidden — skipped silently.
    write_file(root / "handlers.d" / ".disabled" / "handler.json", R"({
        "manifest_version": 1, "name": "hidden", "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] }
    })");
    // No manifest — warning, no entry.
    fs::create_directories(root / "handlers.d" / "stub");
    // Valid one.
    write_file(root / "handlers.d" / "ok" / "handler.json", R"({
        "manifest_version": 1, "name": "ok", "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] }
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    std::vector<std::string> warnings;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err, &warnings));
    REQUIRE(mcp.servers.size() == 1);
    REQUIRE(mcp.servers.front().name == "ok");
    fs::remove_all(root);
}

// A handlers.d/ symlink whose target moved (e.g. the checkout was renamed)
// used to be skipped in complete silence, leaving only the downstream
// "mcp.call is enabled but no servers are configured" error with nothing
// pointing at the cause. The entry must name itself and its dead target.
TEST_CASE("handlers_dir: broken symlink warns instead of skipping silently",
          "[handlers_dir][nominal]")
{
    auto root = make_tmp_root("dangling");
    fs::create_directories(root / "handlers.d");
    REQUIRE(test_support::make_directory_link(root / "gone" / "market_mcp",
                                              root / "handlers.d" / "market"));

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    std::vector<std::string> warnings;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err, &warnings));
    REQUIRE(mcp.servers.empty());

    bool named_the_dead_link = false;
    for (const auto &w : warnings)
    {
        if (w.find("market") != std::string::npos &&
            w.find("broken symlink") != std::string::npos &&
            w.find("market_mcp") != std::string::npos)
        {
            named_the_dead_link = true;
        }
    }
    REQUIRE(named_the_dead_link);
    fs::remove_all(root);
}

// The always-emitted summary is what tells an operator "the loader looked
// here and found nothing" versus "the loader never looked".
TEST_CASE("handlers_dir: emits a scanned/wired summary",
          "[handlers_dir][nominal]")
{
    auto root = make_tmp_root("summary");
    write_file(root / "handlers.d" / "ok" / "handler.json", R"({
        "manifest_version": 1, "name": "ok", "transport": "stdio",
        "command": { "argv": ["/usr/bin/true"] }
    })");

    recept::McpConfig mcp;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::vector<std::string> allowed;
    std::string err;
    std::vector<std::string> warnings;
    REQUIRE(recept::merge_handlers_d((root / "handlers.d").string(), mcp,
                                     overrides, allowed, &err, &warnings));
    REQUIRE(mcp.servers.size() == 1);

    bool has_summary = false;
    for (const auto &w : warnings)
    {
        if (w.find("scanned 1 entry") != std::string::npos &&
            w.find("wired 1 server") != std::string::npos)
        {
            has_summary = true;
        }
    }
    REQUIRE(has_summary);
    fs::remove_all(root);
}
