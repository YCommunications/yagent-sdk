// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/reverse_channel.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <string>
#include <thread>

namespace recept = y_agent_receptacle;
using json = nlohmann::json;

TEST_CASE("reverse channel wraps requests and correlates raw replies",
          "[mcp][reverse]")
{
    recept::ReverseChannelHub hub;
    recept::McpServerConfig server;
    server.name = "ynews";
    server.transport = "http";
    server.reverse_channel.enabled = true;
    server.reverse_channel.peer_session_id =
        "00112233445566778899aabbccddeeff";
    server.reverse_channel.timeout = std::chrono::seconds(1);

    int audits = 0;
    hub.set_transport(
        [&](const std::string &session_id,
            const std::string &wire,
            const std::string &message_id,
            std::chrono::milliseconds,
            std::string *)
        {
            REQUIRE(session_id ==
                    server.reverse_channel.peer_session_id);
            const auto outbound = recept::decode(wire);
            REQUIRE(outbound);
            REQUIRE(outbound->message_id == message_id);
            REQUIRE(outbound->capability == "mcp.server_request");
            const json wrapped = json::parse(std::string(
                outbound->payload.begin(), outbound->payload.end()));
            REQUIRE(wrapped["server"] == "ynews");
            REQUIRE(wrapped["request"]["method"] ==
                    "sampling/createMessage");

            const std::string response =
                json{{"jsonrpc", "2.0"},
                     {"id", wrapped["request"]["id"]},
                     {"result", {{"model", "test"}}}}
                    .dump();
            recept::Envelope reply;
            reply.message_id = "peer-response";
            reply.reply_to = message_id;
            reply.capability = "mcp.server_request";
            reply.payload.assign(response.begin(), response.end());
            REQUIRE(hub.handle_reply(
                "ffeeddccbbaa99887766554433221100",
                recept::encode_json(reply)));
            REQUIRE(hub.handle_reply(session_id,
                                     recept::encode_json(reply)));
            return true;
        },
        [&](const recept::AuditRecord &record)
        {
            ++audits;
            REQUIRE(record.capability == "mcp.server_request");
            REQUIRE(record.status == recept::DispatchStatus::Ok);
        });

    const std::string response = hub.forward(
        server,
        R"({"jsonrpc":"2.0","id":7,"method":"sampling/createMessage","params":{"messages":[{"role":"user","content":"hi"}]}})");
    REQUIRE(json::parse(response)["id"] == 7);
    REQUIRE(json::parse(response)["result"]["model"] == "test");
    REQUIRE(audits == 1);
}

TEST_CASE("reverse channel times out with a correlated JSON-RPC error",
          "[mcp][reverse]")
{
    recept::ReverseChannelHub hub;
    recept::McpServerConfig server;
    server.name = "ynews";
    server.reverse_channel.enabled = true;
    server.reverse_channel.peer_session_id =
        "00112233445566778899aabbccddeeff";
    server.reverse_channel.timeout = std::chrono::milliseconds(10);

    int audits = 0;
    hub.set_transport(
        [](const std::string &, const std::string &, const std::string &,
           std::chrono::milliseconds, std::string *)
        { return true; },
        [&](const recept::AuditRecord &record)
        {
            ++audits;
            REQUIRE(record.status ==
                    recept::DispatchStatus::HandlerError);
        });
    const json response = json::parse(hub.forward(
        server,
        R"({"jsonrpc":"2.0","id":"sample","method":"sampling/createMessage"})"));
    REQUIRE(response["id"] == "sample");
    REQUIRE(response.contains("error"));
    REQUIRE(audits == 1);
}

TEST_CASE("reverse channel SSE framing handles split multiline events",
          "[mcp][reverse][sse]")
{
    std::string buffer;
    REQUIRE(agent::plugin::util::feed_sse(
                &buffer, "event: message\r\ndata: {\"a\":\r\n")
                .empty());
    const auto events = agent::plugin::util::feed_sse(
        &buffer, "data: 1}\r\n\r\n");
    REQUIRE(events == std::vector<std::string>{"{\"a\":\n1}"});
    REQUIRE(buffer.empty());
}

// SIGHUP rebuilds the MCP clients, and tearing one down joins its SSE
// listener thread. If that thread were still parked in forward(), the join
// would hold McpServerManager::mu_ for a whole reverse timeout — so a drain
// releases parked requests and fails new ones fast until the rebuild lands.
TEST_CASE("reverse channel drain releases parked requests for a reload",
          "[mcp][reverse][reload]")
{
    recept::ReverseChannelHub hub;
    recept::McpServerConfig server;
    server.name = "ynews";
    server.transport = "http";
    server.reverse_channel.enabled = true;
    server.reverse_channel.peer_session_id =
        "00112233445566778899aabbccddeeff";
    // Long enough that a hung forward() would fail the test by timing out.
    server.reverse_channel.timeout = std::chrono::seconds(60);

    // The send callback runs after forward() has registered the pending
    // entry, so signalling from inside it means "the request is parked".
    std::mutex sent_mu;
    std::condition_variable sent_cv;
    bool sent = false;
    hub.set_transport(
        [&](const std::string &, const std::string &, const std::string &,
            std::chrono::milliseconds, std::string *)
        {
            {
                std::lock_guard<std::mutex> lock(sent_mu);
                sent = true;
            }
            sent_cv.notify_all();
            return true;
        });

    std::string parked;
    std::thread worker([&]
                       { parked = hub.forward(
                             server,
                             R"({"jsonrpc":"2.0","id":9,"method":"sampling/createMessage"})"); });
    {
        std::unique_lock<std::mutex> lock(sent_mu);
        REQUIRE(sent_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&]
                                 { return sent; }));
    }

    const auto started = std::chrono::steady_clock::now();
    hub.begin_drain();
    worker.join();
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE(elapsed < std::chrono::seconds(5));
    const json released = json::parse(parked);
    REQUIRE(released["id"] == 9);
    REQUIRE(released["error"]["message"] == "reverse MCP channel reloading");

    // New requests fail fast while the reload is in progress...
    const json during = json::parse(hub.forward(
        server, R"({"jsonrpc":"2.0","id":11,"method":"ping"})"));
    REQUIRE(during["error"]["message"] == "reverse MCP channel reloading");

    // ...and the hub is live again for the rebuilt clients.
    hub.end_drain();
    bool replied = false;
    hub.set_transport(
        [&](const std::string &, const std::string &,
            const std::string &message_id, std::chrono::milliseconds,
            std::string *)
        {
            const std::string body =
                json{{"jsonrpc", "2.0"}, {"id", 12}, {"result", json::object()}}
                    .dump();
            recept::Envelope reply;
            reply.message_id = "peer-response";
            reply.reply_to = message_id;
            reply.capability = "mcp.server_request";
            reply.payload.assign(body.begin(), body.end());
            replied = hub.handle_reply(
                server.reverse_channel.peer_session_id,
                recept::encode_json(reply));
            return true;
        });
    const json after = json::parse(hub.forward(
        server, R"({"jsonrpc":"2.0","id":12,"method":"ping"})"));
    REQUIRE(replied);
    REQUIRE(after["result"].is_object());
}

TEST_CASE("reverse channel cancellation is scoped to one listener generation",
          "[mcp][reverse][cancel]")
{
    recept::ReverseChannelHub hub;
    recept::McpServerConfig first;
    first.name = "ynews";
    first.reverse_channel.enabled = true;
    first.reverse_channel.peer_session_id =
        "00112233445566778899aabbccddeeff";
    first.reverse_channel.timeout = std::chrono::seconds(60);
    recept::McpServerConfig second = first;
    second.name = "other";
    second.reverse_channel.peer_session_id =
        "ffeeddccbbaa99887766554433221100";

    std::mutex sent_mu;
    std::condition_variable sent_cv;
    int sent = 0;
    hub.set_transport(
        [&](const std::string &, const std::string &, const std::string &,
            std::chrono::milliseconds, std::string *)
        {
            {
                std::lock_guard<std::mutex> lock(sent_mu);
                ++sent;
            }
            sent_cv.notify_all();
            return true;
        });

    auto first_cancel = std::make_shared<std::atomic<bool>>(false);
    auto second_cancel = std::make_shared<std::atomic<bool>>(false);
    auto first_result = std::async(std::launch::async, [&]
                                   { return hub.forward(
                                         first, R"({"jsonrpc":"2.0","id":"first","method":"ping"})",
                                         first_cancel); });
    auto second_result = std::async(std::launch::async, [&]
                                    { return hub.forward(
                                          second, R"({"jsonrpc":"2.0","id":"second","method":"ping"})",
                                          second_cancel); });
    {
        std::unique_lock<std::mutex> lock(sent_mu);
        REQUIRE(sent_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&]
                                 { return sent == 2; }));
    }

    hub.cancel_pending(first_cancel, "first listener replaced");
    REQUIRE(first_result.wait_for(std::chrono::seconds(1)) ==
            std::future_status::ready);
    REQUIRE(second_result.wait_for(std::chrono::milliseconds(0)) ==
            std::future_status::timeout);
    const json cancelled = json::parse(first_result.get());
    REQUIRE(cancelled["id"] == "first");
    REQUIRE(cancelled["error"]["message"] == "first listener replaced");

    const json queued = json::parse(hub.forward(
        first, R"({"jsonrpc":"2.0","id":"queued","method":"ping"})",
        first_cancel));
    REQUIRE(queued["id"] == "queued");
    REQUIRE(queued["error"]["message"] == "reverse MCP session closing");

    hub.cancel_pending(second_cancel, "test complete");
    REQUIRE(second_result.wait_for(std::chrono::seconds(1)) ==
            std::future_status::ready);
    REQUIRE(json::parse(second_result.get())["id"] == "second");
}
