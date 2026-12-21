// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// NetAlertPump critical-alert analysis.
//
// Coverage:
//   * wants_analysis: critical alerts only, never a recovery notice.
//   * analyze_finding: evidence args (detector, hours, nodes — incidents give
//     their node list, "network" is left to the evidence tool), the model sees
//     the evidence without raw epochs, the result leads with the alert it
//     analyses.
//   * fallbacks: model failure → the evidence highlights, labelled; a passed
//     deadline → a timeout note without calling the MCP server at all.
//   * news_citation: title, source, date and time, link — verbatim from the
//     finding's article; no date line when it has none, nothing for network
//     findings.
//
// Fake McpClient/LlmClient subclasses stand in for the wire; the plugin is
// never touched by analyze_finding.
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/mcp_client.h"
#include "y_llm_bridge/net_alert_pump.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

using namespace y_llm_bridge;
using json = nlohmann::json;

namespace
{
    class FakeMcp final : public McpClient
    {
    public:
        FakeMcp() : McpClient(Config{}) {}
        bool started() const override { return true; }

        CallResult call_raw(const std::string &request_json,
                            std::chrono::milliseconds timeout) override
        {
            requests.push_back(json::parse(request_json));
            timeouts.push_back(timeout);
            CallResult out;
            out.ok = true;
            out.response_json =
                json{{"jsonrpc", "2.0"},
                     {"id", requests.back()["id"]},
                     {"result", {{"structuredContent", evidence}}}}
                    .dump();
            return out;
        }

        json evidence = {
            {"detector", "node_unreachable"},
            {"window_start_unix", 1780000000},
            {"window_start_unix_utc", "2026-05-28T20:26:40Z"},
            {"questions", "Is the node down or crash-looping?"},
            {"highlights", {"node-b answered 71% of polls in the last 10h", "node-b restarted 3 time(s) in the last 10h"}},
        };
        std::vector<json> requests;
        std::vector<std::chrono::milliseconds> timeouts;
    };

    class FakeLlm final : public LlmClient
    {
    public:
        FakeLlm() : LlmClient(LlmServerConfig{}) {}

        ChatCompletionResult chat_completion(const ChatCompletionRequest &req) override
        {
            requests.push_back(req);
            return result;
        }

        ChatCompletionResult result = []
        {
            ChatCompletionResult r;
            r.status = ChatCompletionStatus::Ok;
            r.content = "Likely cause: node-b is crash-looping (3 restarts in 10h).\n"
                        "Next check: the node's service logs around 19:30 UTC.";
            return r;
        }();
        std::vector<ChatCompletionRequest> requests;
    };

    const json kCritical = {
        {"detector", "node_unreachable"},
        {"severity", "critical"},
        {"node_url", "https://node-b:81"},
        {"summary", "https://node-b:81 unreachable for 3 consecutive polls (timeout)"},
        {"alert_id", "node_unreachable|https://node-b:81|ok|1780000000"},
    };

    struct Rig
    {
        std::shared_ptr<FakeMcp> mcp = std::make_shared<FakeMcp>();
        std::shared_ptr<FakeLlm> llm = std::make_shared<FakeLlm>();
        NetAlertPump pump;

        Rig() : pump(mcp, llm, nullptr, config()) {}

        static NetAlertPump::Config config()
        {
            NetAlertPump::Config cfg;
            cfg.analysis_tool_name = "net_analyze";
            return cfg;
        }

        std::string analyze(const json &finding,
                            std::chrono::seconds budget = std::chrono::minutes(15))
        {
            return pump.analyze_finding(finding.dump(),
                                        std::chrono::steady_clock::now() + budget);
        }
    };

} // namespace

TEST_CASE("analysis: only critical alerts are analysed, never recoveries",
          "[net_alert_pump][analysis]")
{
    CHECK(NetAlertPump::wants_analysis(kCritical.dump()));

    json warning = kCritical;
    warning["severity"] = "warning";
    CHECK_FALSE(NetAlertPump::wants_analysis(warning.dump()));

    json recovered = kCritical;
    recovered["summary"] = "https://node-b:81 node_unreachable recovered (was critical)";
    CHECK_FALSE(NetAlertPump::wants_analysis(recovered.dump()));

    CHECK_FALSE(NetAlertPump::wants_analysis("not json"));
}

TEST_CASE("analysis: evidence for the alert's node, explained by the model",
          "[net_alert_pump][analysis]")
{
    Rig rig;
    const std::string text = rig.analyze(kCritical);

    REQUIRE(rig.mcp->requests.size() == 1);
    const json &call = rig.mcp->requests[0]["params"];
    CHECK(call["name"] == "net_analyze");
    CHECK(call["arguments"]["detector"] == "node_unreachable");
    CHECK(call["arguments"]["hours"] == 10);
    CHECK(call["arguments"]["nodes"] == json::array({"https://node-b:81"}));
    // Bounded by the alert deadline (15 min), never "no deadline".
    CHECK(rig.mcp->timeouts[0] > std::chrono::minutes(14));
    CHECK(rig.mcp->timeouts[0] <= std::chrono::minutes(15));

    REQUIRE(rig.llm->requests.size() == 1);
    const auto &req = rig.llm->requests[0];
    CHECK_FALSE(req.exclusive); // never blocks user chats
    CHECK(req.timeout > std::chrono::seconds(0));
    CHECK(req.timeout <= std::chrono::minutes(15));
    const std::string &prompt = req.messages.at(1).content;
    CHECK(prompt.find("unreachable for 3 consecutive polls") != std::string::npos);
    CHECK(prompt.find("Is the node down or crash-looping?") != std::string::npos);
    CHECK(prompt.find("2026-05-28T20:26:40Z") != std::string::npos);
    CHECK(prompt.find("1780000000,") == std::string::npos); // raw epoch dropped

    CHECK(text.rfind("🔎 Analysis — https://node-b:81 unreachable", 0) == 0);
    CHECK(text.find("Likely cause: node-b is crash-looping") != std::string::npos);
}

TEST_CASE("analysis: an incident is analysed across its nodes",
          "[net_alert_pump][analysis]")
{
    Rig rig;
    json incident = kCritical;
    incident["incident"] = {
        {"size", 3},
        {"nodes", {"https://node-a:81", "https://node-b:81", "network"}}};
    rig.analyze(incident);
    CHECK(rig.mcp->requests.at(0)["params"]["arguments"]["nodes"] ==
          json::array({"https://node-a:81", "https://node-b:81"}));

    Rig network;
    json directory = kCritical;
    directory["detector"] = "directory_change";
    directory["node_url"] = "network";
    network.analyze(directory);
    CHECK_FALSE(network.mcp->requests.at(0)["params"]["arguments"].contains("nodes"));
}

TEST_CASE("analysis: model failure falls back to the evidence highlights",
          "[net_alert_pump][analysis]")
{
    Rig rig;
    rig.llm->result = ChatCompletionResult{};
    rig.llm->result.status = ChatCompletionStatus::ServerUnreachable;
    rig.llm->result.error_message = "connection refused";

    const std::string text = rig.analyze(kCritical);
    CHECK(text.find("• node-b answered 71% of polls in the last 10h") != std::string::npos);
    CHECK(text.find("• node-b restarted 3 time(s)") != std::string::npos);
    CHECK(text.find("Automatic analysis unavailable: model error: connection refused") != std::string::npos);
}

TEST_CASE("analysis: a passed deadline sends a timeout note, no work",
          "[net_alert_pump][analysis]")
{
    Rig rig;
    const std::string text = rig.analyze(kCritical, std::chrono::seconds(-1));
    CHECK(rig.mcp->requests.empty());
    CHECK(rig.llm->requests.empty());
    CHECK(text.find("Could not analyse this alert: timed out after 15 min") != std::string::npos);
}

TEST_CASE("citation: a news alert names the article's date and time",
          "[net_alert_pump][citation]")
{
    const json finding = {
        {"severity", "warning"},
        {"summary", "Storm makes landfall"},
        {"article", {{"title", "Sturm erreicht die Küste"}, {"source", "tagesschau"}, {"url", "https://example.test/storm"}, {"published", 1795500300}, {"published_at", "2026-11-18 06:05 PST"}}},
    };
    CHECK(NetAlertPump::news_citation(finding.dump()) ==
          "\n📰 Sturm erreicht die Küste — tagesschau\n"
          "🕒 2026-11-18 06:05 PST\n"
          "https://example.test/storm");

    // A date-only item, and one with no date (an older y-news): no 🕒 line
    // without a date, nothing invented.
    json date_only = finding;
    date_only["article"]["published_at"] = "2026-11-18";
    CHECK(NetAlertPump::news_citation(date_only.dump()).find("🕒 2026-11-18\n") !=
          std::string::npos);
    json undated = finding;
    undated["article"].erase("published_at");
    CHECK(NetAlertPump::news_citation(undated.dump()) ==
          "\n📰 Sturm erreicht die Küste — tagesschau\n"
          "https://example.test/storm");

    // Network findings carry no link, so they get no citation at all.
    CHECK(NetAlertPump::news_citation(kCritical.dump()).empty());
    CHECK(NetAlertPump::news_citation("not json").empty());
}
