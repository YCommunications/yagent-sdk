// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include "y_llm_bridge/y_mcp_client.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace y_llm_bridge;
using json = nlohmann::json;

TEST_CASE("Y MCP client inherits the complete MCP lifecycle",
          "[mcp_client][y]")
{
    std::vector<std::string> methods;
    std::vector<std::uint32_t> ttls;
    const std::string session = "00112233445566778899aabbccddeeff";

    YMcpClient::RawCall transport =
        [&](const std::string &target_session,
            const std::string &target_server,
            const std::string &request_json,
            std::chrono::milliseconds timeout,
            std::uint32_t ttl)
    {
        REQUIRE(target_session == session);
        REQUIRE(target_server == "netmon");
        REQUIRE(ttl >=
                static_cast<std::uint32_t>(
                    (timeout.count() + 999) / 1000 + 15));
        ttls.push_back(ttl);

        const json request = json::parse(request_json);
        const std::string method =
            request.value("method", std::string{});
        methods.push_back(method);

        VaultClient::CallResult response;
        response.ok = true;
        if (method == "notifications/initialized")
        {
            response.response_json = "{}";
        }
        else if (method == "initialize")
        {
            response.response_json =
                json{{"jsonrpc", "2.0"},
                     {"id", request["id"]},
                     {"result",
                      {{"protocolVersion", "2024-11-05"},
                       {"capabilities", {{"tools", json::object()}}},
                       {"serverInfo",
                        {{"name", "netmon"}, {"version", "remote"}}},
                       {"instructions", "Inspect the Y network."}}}}
                    .dump();
        }
        else if (method == "tools/list")
        {
            response.response_json =
                json{{"jsonrpc", "2.0"},
                     {"id", request["id"]},
                     {"result",
                      {{"tools",
                        json::array(
                            {{{"name", "net_status"},
                              {"description", "Network status"},
                              {"inputSchema",
                               {{"type", "object"}}}}})}}}}
                    .dump();
        }
        else if (method == "ping")
        {
            response.response_json =
                json{{"jsonrpc", "2.0"},
                     {"id", request["id"]},
                     {"result", json::object()}}
                    .dump();
        }
        else if (method == "tools/call")
        {
            response.response_json =
                json{{"jsonrpc", "2.0"},
                     {"id", request["id"]},
                     {"result",
                      {{"content",
                        json::array({{{"type", "text"},
                                      {"text", "remote ok"}}})}}}}
                    .dump();
        }
        return response;
    };

    McpClient::Config config;
    config.url.clear();
    config.timeout_seconds = 5;
    YMcpClient client(std::move(config), std::move(transport), session,
                      "netmon");

    std::string error;
    REQUIRE(client.start(&error));
    REQUIRE(client.started());
    REQUIRE(client.server_name() == "netmon");
    REQUIRE(client.server_version() == "remote");
    REQUIRE(client.server_instructions() == "Inspect the Y network.");
    REQUIRE(client.tools().size() == 1);
    REQUIRE(client.tools().front().name == "net_status");
    REQUIRE(client.ping(&error));

    const auto call = client.call_tool(
        "net_status", "{}", std::chrono::seconds(7));
    REQUIRE(call.ok);
    REQUIRE(json::parse(call.response_json)["result"]["content"][0]["text"] ==
            "remote ok");
    REQUIRE(methods ==
            std::vector<std::string>{"initialize",
                                     "notifications/initialized",
                                     "tools/list", "ping", "tools/call"});
    REQUIRE_FALSE(ttls.empty());
}

TEST_CASE("Y MCP client reports an unconfigured envelope transport",
          "[mcp_client][y]")
{
    McpClient::Config config;
    config.url.clear();
    YMcpClient client(std::move(config), std::shared_ptr<VaultClient>{},
                      "00112233445566778899aabbccddeeff", "netmon");

    const auto response = client.call_raw(
        R"({"jsonrpc":"2.0","id":17,"method":"ping"})",
        std::chrono::seconds(1));
    REQUIRE_FALSE(response.ok);
    REQUIRE(response.error == "not_configured");
    REQUIRE(json::parse(response.response_json)["id"] == 17);
}

TEST_CASE("Y envelope in-flight gates are isolated per session",
          "[mcp_client][y][alerts][concurrency]")
{
    const std::string interactive =
        "00112233445566778899aabbccddeeff";
    const std::string alerts =
        "ffeeddccbbaa99887766554433221100";
    std::mutex mutex;
    std::condition_variable cv;
    bool alert_entered = false;
    bool interactive_entered = false;
    VaultClient *transport = nullptr;

    VaultClient::Config config;
    config.bound_session_ids = {interactive, alerts};
    config.max_inflight = 1;
    config.send_text =
        [&](const std::string &session_id,
            const std::string &envelope_text,
            const std::string &message_id,
            std::chrono::milliseconds)
    {
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (session_id == alerts)
            {
                alert_entered = true;
                cv.notify_all();
                (void)cv.wait_for(
                    lock, std::chrono::seconds(2),
                    [&]
                    { return interactive_entered; });
            }
            else if (session_id == interactive)
            {
                interactive_entered = true;
                cv.notify_all();
            }
        }

        const json outbound = json::parse(envelope_text);
        agent::plugin::DeliverEvent reply;
        reply.session_id = session_id;
        reply.message_id = "reply-" + message_id;
        reply.text =
            json{{"protocol", "y-agent/1"},
                 {"message_id", reply.message_id},
                 {"reply_to", outbound["message_id"]},
                 {"capability", "mcp.call"}}
                .dump();
        if (transport)
            (void)transport->on_vault_deliver(reply);

        PluginClient::SendTextResult sent;
        sent.ok = true;
        sent.message_id = message_id;
        return sent;
    };

    auto client = std::make_shared<VaultClient>(
        std::shared_ptr<PluginClient>{}, std::move(config));
    transport = client.get();
    VaultClient::CallResult alert_result;
    VaultClient::CallResult interactive_result;

    const auto started = std::chrono::steady_clock::now();
    std::thread parked([&]
                       { alert_result = client->call_raw_over_y(
                             alerts, "netmon",
                             R"({"jsonrpc":"2.0","id":"alert","method":"ping"})",
                             std::chrono::seconds(3), 18); });
    {
        std::unique_lock<std::mutex> lock(mutex);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(1),
                            [&]
                            { return alert_entered; }));
    }
    std::thread interactive_call([&]
                                 { interactive_result = client->call_raw_over_y(
                                       interactive, "netmon",
                                       R"({"jsonrpc":"2.0","id":"tool","method":"ping"})",
                                       std::chrono::seconds(3), 18); });
    parked.join();
    interactive_call.join();
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE(interactive_entered);
    REQUIRE(alert_result.ok);
    REQUIRE(interactive_result.ok);
    REQUIRE(elapsed < std::chrono::seconds(1));
}

TEST_CASE("Y envelope replies cannot cross session boundaries",
          "[mcp_client][y][authorization]")
{
    const std::string interactive =
        "00112233445566778899aabbccddeeff";
    const std::string alerts =
        "ffeeddccbbaa99887766554433221100";
    VaultClient *transport = nullptr;
    std::thread correct_reply;

    VaultClient::Config config;
    config.bound_session_ids = {interactive, alerts};
    config.send_text =
        [&](const std::string &session_id,
            const std::string &envelope_text,
            const std::string &message_id,
            std::chrono::milliseconds)
    {
        REQUIRE(session_id == interactive);
        const json outbound = json::parse(envelope_text);

        agent::plugin::DeliverEvent wrong;
        wrong.session_id = alerts;
        wrong.message_id = "wrong-session";
        wrong.text =
            json{{"protocol", "y-agent/1"},
                 {"message_id", wrong.message_id},
                 {"reply_to", outbound["message_id"]},
                 {"capability", "mcp.call.error"}}
                .dump();
        REQUIRE(transport->on_vault_deliver(wrong).disposition ==
                PluginClient::DeliverDisposition::Ack);

        correct_reply = std::thread(
            [&, reply_to = outbound["message_id"].get<std::string>()]
            {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(20));
                agent::plugin::DeliverEvent right;
                right.session_id = interactive;
                right.message_id = "right-session";
                right.text =
                    json{{"protocol", "y-agent/1"},
                         {"message_id", right.message_id},
                         {"reply_to", reply_to},
                         {"capability", "mcp.call"}}
                        .dump();
                (void)transport->on_vault_deliver(right);
            });

        PluginClient::SendTextResult sent;
        sent.ok = true;
        sent.message_id = message_id;
        return sent;
    };

    auto client = std::make_shared<VaultClient>(
        std::shared_ptr<PluginClient>{}, std::move(config));
    transport = client.get();
    const auto result = client->call_raw_over_y(
        interactive, "netmon",
        R"({"jsonrpc":"2.0","id":"tool","method":"ping"})",
        std::chrono::seconds(1), 16);
    if (correct_reply.joinable())
        correct_reply.join();

    REQUIRE(result.ok);
}

TEST_CASE("Vault watch route file with wrongly typed entries still loads",
          "[vault][alerts][routes]")
{
    // A hand-edited or corrupted file must not stop the bridge starting (the
    // routes are read in VaultClient's constructor): bad entries are skipped.
    const std::string vault = "0123456789abcdef0123456789abcdef";
    const std::string phone = "fedcba9876543210fedcba9876543210";
    const auto dir = std::filesystem::temp_directory_path() /
                     ("y-llm-bridge-badroutes-" +
                      std::to_string(std::chrono::steady_clock::now()
                                         .time_since_epoch()
                                         .count()));
    std::filesystem::create_directories(dir);
    const auto routes_path = (dir / "vault_watch_routes.json").string();
    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    {
        std::ofstream f(routes_path);
        f << json{{"routes",
                   {{"w-num-session", {{"session_id", 42}, {"saved_at", now}}},
                    {"w-str-time", {{"session_id", phone}, {"saved_at", "yesterday"}}},
                    {"w-neg-time", {{"session_id", phone}, {"saved_at", -1}}},
                    {"w-good", {{"session_id", phone}, {"saved_at", now}}}}}}
                 .dump();
    }

    std::vector<std::string> sent_to;
    VaultClient::Config config;
    config.vault_session_id = vault;
    config.routes_path = routes_path;
    config.send_text = [&](const std::string &session_id, const std::string &,
                           const std::string &, std::chrono::milliseconds)
    {
        sent_to.push_back(session_id);
        PluginClient::SendTextResult ok;
        ok.ok = true;
        return ok;
    };
    std::unique_ptr<VaultClient> client;
    REQUIRE_NOTHROW(client = std::make_unique<VaultClient>(
                        std::shared_ptr<PluginClient>{}, std::move(config)));

    agent::plugin::DeliverEvent alert;
    alert.session_id = vault;
    alert.message_id = "alert-1";
    alert.text = json{{"protocol", "y-agent/1"},
                      {"message_id", "alert-1"},
                      {"capability", "custom.alert"},
                      {"payload", {{"watch_id", "w-good"}, {"notify_session_id", vault}, {"symbol", "BTC"}}}}
                     .dump();
    (void)client->on_vault_deliver(alert);
    REQUIRE(sent_to == std::vector<std::string>{phone});

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Vault watch routes survive a bridge restart",
          "[vault][alerts][routes]")
{
    // Strict receptacle (trust_all_forwarders=false) pins notify_session_id to
    // the Analyst<->Vault session, so the bridge's watch_id -> phone-session
    // table is the only way a fired alert reaches the phone. It used to live in
    // memory only: after a restart every alert was dropped as "no user-session
    // route" while the Vault kept the watch alive.
    const std::string vault = "0123456789abcdef0123456789abcdef";
    const std::string phone = "fedcba9876543210fedcba9876543210";
    const auto dir = std::filesystem::temp_directory_path() /
                     ("y-llm-bridge-routes-" +
                      std::to_string(std::chrono::steady_clock::now()
                                         .time_since_epoch()
                                         .count()));
    const auto routes_path = (dir / "vault_watch_routes.json").string();

    {
        VaultClient::Config config;
        config.vault_session_id = vault;
        config.routes_path = routes_path;
        VaultClient before(std::shared_ptr<PluginClient>{}, std::move(config));
        before.remember_watch_route("w-btc", phone);
    }
    REQUIRE(std::filesystem::exists(routes_path));

    std::vector<std::string> sent_to;
    auto make_client = [&](std::string path)
    {
        VaultClient::Config config;
        config.vault_session_id = vault;
        config.routes_path = std::move(path);
        config.send_text = [&](const std::string &session_id,
                               const std::string &, const std::string &,
                               std::chrono::milliseconds)
        {
            sent_to.push_back(session_id);
            PluginClient::SendTextResult ok;
            ok.ok = true;
            return ok;
        };
        return std::make_unique<VaultClient>(std::shared_ptr<PluginClient>{},
                                             std::move(config));
    };
    agent::plugin::DeliverEvent alert;
    alert.session_id = vault;
    alert.message_id = "alert-1";
    alert.text = json{{"protocol", "y-agent/1"},
                      {"message_id", "alert-1"},
                      {"capability", "custom.alert"},
                      {"payload", {{"watch_id", "w-btc"}, {"notify_session_id", vault}, {"symbol", "BTC"}}}}
                     .dump();

    auto after = make_client(routes_path);
    (void)after->on_vault_deliver(alert);
    REQUIRE(sent_to == std::vector<std::string>{phone});

    // Without a persisted table the same alert has nowhere to go.
    sent_to.clear();
    auto memory_only = make_client({});
    (void)memory_only->on_vault_deliver(alert);
    REQUIRE(sent_to.empty());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
