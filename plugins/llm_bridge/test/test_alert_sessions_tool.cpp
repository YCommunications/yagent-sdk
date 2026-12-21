// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// AlertSessionsTool + NetAlertPump runtime recipient management.
//
// Coverage:
//   * pump accessors: seed from Config, set/add/remove semantics, dedupe.
//   * tool: list / add / remove / set / clear round-trips through the pump.
//   * 'current' resolves to the invoking session (invoke_for_session) and
//     fails cleanly when there is no originating session.
//   * malformed ids and unknown actions are rejected without mutating state.
//
// The pump is constructed with null deps — list management never touches
// mcp/llm/plugin (only start() requires them), so no wire stubs needed.
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/alert_sessions_tool.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/mcp_client.h"
#include "y_llm_bridge/net_alert_pump.h"
#include "y_llm_bridge/plugin_client.h"

#include <memory>
#include <string>
#include <vector>

using y_llm_bridge::AlertSessionsTool;
using y_llm_bridge::NetAlertPump;
using y_llm_bridge::ToolResult;

namespace
{
    const std::string kIdA = "00112233445566778899aabbccddeeff";
    const std::string kIdB = "ffeeddccbbaa99887766554433221100";

    std::shared_ptr<NetAlertPump> make_pump(std::vector<std::string> seed = {})
    {
        NetAlertPump::Config cfg;
        cfg.session_ids = std::move(seed);
        return std::make_shared<NetAlertPump>(nullptr, nullptr, nullptr,
                                              std::move(cfg));
    }

} // namespace

TEST_CASE("pump: config seeds the runtime list; set/add/remove mutate it",
          "[alert_sessions]")
{
    auto pump = make_pump({kIdA});
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA});

    REQUIRE(pump->add_session(kIdB));
    REQUIRE_FALSE(pump->add_session(kIdB)); // dedupe
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA, kIdB});

    REQUIRE(pump->remove_session(kIdA));
    REQUIRE_FALSE(pump->remove_session(kIdA)); // already gone
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdB});

    pump->set_session_ids({kIdA, kIdB});
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA, kIdB});
}

TEST_CASE("pump: targeted findings never fan out across Y sessions",
          "[alert_sessions][routing]")
{
    const std::vector<std::string> configured{kIdA, kIdB};
    REQUIRE(NetAlertPump::recipients_for_target(configured, "") == configured);
    REQUIRE(NetAlertPump::recipients_for_target(configured, "global") ==
            configured);
    REQUIRE(NetAlertPump::recipients_for_target(configured, kIdA) ==
            std::vector<std::string>{kIdA});
    REQUIRE(NetAlertPump::recipients_for_target(configured, "not-subscribed")
                .empty());
}

TEST_CASE("pump: provider-resolved subscribers narrow the fan-out",
          "[alert_sessions][routing]")
{
    // a monitoring server applies each session's alert-type subscription (net_alert_prefs
    // — "stop sending RTT spike alerts") at lease time and returns the eligible
    // sessions on the finding. We intersect that with the recipients we still
    // hold, in our own order, and never invent one back.
    const std::vector<std::string> configured{kIdA, kIdB};
    REQUIRE(NetAlertPump::subscribed_recipients(configured, {kIdB}) ==
            std::vector<std::string>{kIdB});
    REQUIRE(NetAlertPump::subscribed_recipients(configured, {kIdB, kIdA}) ==
            configured); // configured order wins, not the server's
    // Everyone muted this type → nobody is sent to (the caller skips it).
    REQUIRE(NetAlertPump::subscribed_recipients(configured, {}).empty());
    // A session dropped from the list since the poll is not resurrected.
    REQUIRE(NetAlertPump::subscribed_recipients({kIdA}, {kIdB}).empty());
}

TEST_CASE("pump: stop/start is reusable across MCP server bounces",
          "[alert_sessions][lifecycle]")
{
    auto mcp = std::make_shared<y_llm_bridge::McpClient>(
        y_llm_bridge::McpClient::Config{});
    auto llm = std::make_shared<y_llm_bridge::LlmClient>(
        y_llm_bridge::LlmServerConfig{});
    auto plugin = std::make_shared<y_llm_bridge::PluginClient>(
        y_llm_bridge::PluginClient::Config{});
    NetAlertPump::Config cfg;
    cfg.reconnect_backoff_seconds = 1;
    NetAlertPump pump(mcp, llm, plugin, std::move(cfg));

    REQUIRE(pump.start());
    pump.stop();
    CHECK_FALSE(pump.running());
    REQUIRE(pump.start());
    pump.stop();
    CHECK_FALSE(pump.running());
}

TEST_CASE("tool: list/add/remove/set/clear round-trip", "[alert_sessions]")
{
    auto pump = make_pump({kIdA, kIdB});
    pump->set_session_ids({});
    AlertSessionsTool tool(pump);

    ToolResult r = tool.invoke(R"({"action":"list"})");
    REQUIRE(r.ok);
    REQUIRE(r.content.find("No alert recipients") != std::string::npos);

    r = tool.invoke(R"({"action":"add","session_ids":[")" + kIdA + R"("]})");
    REQUIRE(r.ok);
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA});

    r = tool.invoke(R"({"action":"set","session_ids":[")" + kIdB + "\",\"" +
                    kIdA + R"("]})");
    REQUIRE(r.ok);
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdB, kIdA});

    r = tool.invoke(R"({"action":"remove","session_ids":[")" + kIdB + R"("]})");
    REQUIRE(r.ok);
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA});

    r = tool.invoke(R"({"action":"clear"})");
    REQUIRE(r.ok);
    REQUIRE(pump->session_ids().empty());
}

TEST_CASE("tool: 'current' resolves to the invoking session",
          "[alert_sessions]")
{
    auto pump = make_pump({kIdA});
    pump->set_session_ids({});
    AlertSessionsTool tool(pump);

    ToolResult r = tool.invoke_for_session(
        kIdA, R"({"action":"add","session_ids":["current"]})");
    REQUIRE(r.ok);
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA});

    // No originating session (plain invoke) → clean error, no mutation.
    r = tool.invoke(R"({"action":"add","session_ids":["current"]})");
    REQUIRE_FALSE(r.ok);
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA});
}

TEST_CASE("tool: add/remove without session_ids default to the invoking "
          "session",
          "[alert_sessions]")
{
    auto pump = make_pump({kIdA});
    pump->set_session_ids({});
    AlertSessionsTool tool(pump);

    // "subscribe me" shape: add with no ids acts on the caller's session.
    ToolResult r = tool.invoke_for_session(kIdA, R"({"action":"add"})");
    REQUIRE(r.ok);
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA});

    // "unsubscribe me" shape.
    r = tool.invoke_for_session(kIdA, R"({"action":"remove"})");
    REQUIRE(r.ok);
    REQUIRE(pump->session_ids().empty());

    // set stays explicit — replacing the whole list needs intent.
    r = tool.invoke_for_session(kIdA, R"({"action":"set"})");
    REQUIRE_FALSE(r.ok);

    // No originating session (plain invoke) still errors for bare add.
    r = tool.invoke(R"({"action":"add"})");
    REQUIRE_FALSE(r.ok);
}

TEST_CASE("tool: add rejects sessions absent from configured recipients",
          "[alert_sessions]")
{
    auto pump = make_pump({kIdA});
    AlertSessionsTool tool(pump);

    ToolResult r = tool.invoke_for_session(kIdB, R"({"action":"add"})");
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.error_message.find("not configured for alerts") !=
            std::string::npos);
    REQUIRE(r.error_message.find("alert_session_ids") != std::string::npos);
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA});
}

TEST_CASE("tool: malformed input is rejected without mutating state",
          "[alert_sessions]")
{
    auto pump = make_pump({kIdA});
    AlertSessionsTool tool(pump);

    // Wrong length / uppercase / non-hex.
    for (const std::string bad :
         {"abc", "00112233445566778899AABBCCDDEEFF",
          "zz112233445566778899aabbccddeeff"})
    {
        ToolResult r = tool.invoke(R"({"action":"add","session_ids":[")" +
                                   bad + R"("]})");
        REQUIRE_FALSE(r.ok);
    }
    ToolResult r = tool.invoke(R"({"action":"promote"})");
    REQUIRE_FALSE(r.ok);
    r = tool.invoke(R"({"action":"add"})"); // ids missing
    REQUIRE_FALSE(r.ok);
    r = tool.invoke("not json");
    REQUIRE_FALSE(r.ok);
    REQUIRE(pump->session_ids() == std::vector<std::string>{kIdA});

    // Null pump (alert pump disabled in config) → informative error.
    AlertSessionsTool disabled(nullptr);
    r = disabled.invoke(R"({"action":"list"})");
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.error_message.find("not running") != std::string::npos);
}

// --- narration persona ------------------------------------------------------
// The built-in personas are a contract with the monitoring server, not prose:
// lease_alerts() merges correlated alerts into ONE finding carrying an
// `incident` block, and a persona that only knows how to describe a single
// node/metric silently throws that breadth away (a 20-node outage narrated as
// one node). Pin the clause here so it cannot be edited out unnoticed.

TEST_CASE("pump: the default network persona narrates incidents as incidents",
          "[alert_sessions]")
{
    NetAlertPump::Config cfg; // no persona, no wait tool
    NetAlertPump pump(nullptr, nullptr, nullptr, cfg);
    const std::string &persona = pump.persona();

    REQUIRE(persona.find("Y Network monitor") != std::string::npos);
    REQUIRE(persona.find("`incident`") != std::string::npos);
    REQUIRE(persona.find("incident.size") != std::string::npos);
    REQUIRE(persona.find("incident.nodes") != std::string::npos);
    REQUIRE(persona.find("incident.detectors") != std::string::npos);
    // …and it must say what NOT to do, not merely mention the field.
    REQUIRE(persona.find("Never describe an incident as affecting one node") != std::string::npos);
}

TEST_CASE("pump: a news queue keeps the news persona; an explicit one wins",
          "[alert_sessions]")
{
    NetAlertPump::Config news;
    news.wait_tool_name = "news_wait_alert";
    NetAlertPump news_pump(nullptr, nullptr, nullptr, news);
    REQUIRE(news_pump.persona().find("news watch") != std::string::npos);
    // The network-only incident clause must not leak into news narration.
    REQUIRE(news_pump.persona().find("incident.size") == std::string::npos);
    // y-news carries nine languages and the finding keeps the article's
    // original-language title, so the English rule is load-bearing: without it
    // the operator gets German or French alerts.
    REQUIRE(news_pump.persona().find("IN ENGLISH") != std::string::npos);

    NetAlertPump::Config custom;
    custom.persona = "Speak only in haiku.";
    NetAlertPump custom_pump(nullptr, nullptr, nullptr, custom);
    REQUIRE(custom_pump.persona() == "Speak only in haiku.");
}
