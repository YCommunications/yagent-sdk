// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Unit tests — SSE frame parser + sampling params → ChatCompletionRequest.
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/mcp_sampling_receiver.h"

#include "agent/plugin_util.h"
#include "y_llm_bridge/vault_client.h"
#include "y_llm_bridge/y_sampling_responder.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace
{

    class FakeSamplingLlm final : public y_llm_bridge::LlmClient
    {
    public:
        FakeSamplingLlm() : LlmClient({}) {}

        y_llm_bridge::ChatCompletionResult chat_completion(
            const y_llm_bridge::ChatCompletionRequest &request) override
        {
            ++calls;
            last_request = request;
            y_llm_bridge::ChatCompletionResult result;
            result.status = status;
            result.http_status = http_status;
            result.error_message = error_message;
            if (status == y_llm_bridge::ChatCompletionStatus::Ok)
                result.content = "contextual judgement";
            result.model_used = "fake-model";
            result.completion_tokens = 12;
            return result;
        }

        y_llm_bridge::ChatCompletionRequest last_request;
        int calls = 0;
        // Scripted outcome; defaults to a normal completion.
        y_llm_bridge::ChatCompletionStatus status =
            y_llm_bridge::ChatCompletionStatus::Ok;
        int http_status = 0;
        std::string error_message;
    };

    const char kBase64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string encode_base64(const std::string &input)
    {
        std::string output;
        std::uint32_t accumulator = 0;
        int bits = -6;
        for (unsigned char value : input)
        {
            accumulator = (accumulator << 8) | value;
            bits += 8;
            while (bits >= 0)
            {
                output.push_back(kBase64[(accumulator >> bits) & 0x3f]);
                bits -= 6;
            }
        }
        if (bits > -6)
            output.push_back(kBase64[((accumulator << 8) >> (bits + 8)) & 0x3f]);
        while (output.size() % 4)
            output.push_back('=');
        return output;
    }

    std::string decode_base64(const std::string &input)
    {
        std::vector<int> table(256, -1);
        for (int i = 0; i < 64; ++i)
            table[static_cast<unsigned char>(kBase64[i])] = i;
        std::string output;
        std::uint32_t accumulator = 0;
        int bits = -8;
        for (unsigned char value : input)
        {
            if (table[value] < 0)
                break;
            accumulator = (accumulator << 6) |
                          static_cast<std::uint32_t>(table[value]);
            bits += 6;
            if (bits >= 0)
            {
                output.push_back(static_cast<char>(
                    (accumulator >> bits) & 0xff));
                bits -= 8;
            }
        }
        return output;
    }

} // namespace

using nlohmann::json;
using y_llm_bridge::ChatCompletionRequest;
using y_llm_bridge::McpSamplingReceiver;
using y_llm_bridge::SamplingCore;

TEST_CASE("mcp_sampling: feed_sse reassembles multi-line data events",
          "[mcp][sampling][sse]")
{
    std::string buf;
    // Split across chunks mid-event and mid-line.
    auto a = agent::plugin::util::feed_sse(
        &buf, "data: {\"jsonrpc\":\"2.0\",\"id\":1,\n");
    REQUIRE(a.empty());
    auto b = agent::plugin::util::feed_sse(
        &buf, "data: \"method\":\"ping\"}\n\n");
    REQUIRE(b.size() == 1);
    REQUIRE(b[0].find("\"method\":\"ping\"") != std::string::npos);

    // CRLF-delimited event.
    auto c = agent::plugin::util::feed_sse(
        &buf, "data: {\"x\":1}\r\n\r\n");
    REQUIRE(c.size() == 1);
    REQUIRE(c[0] == "{\"x\":1}");
}

TEST_CASE("mcp_sampling: feed_sse ignores comment/event fields",
          "[mcp][sampling][sse]")
{
    std::string buf;
    auto ev = agent::plugin::util::feed_sse(
        &buf,
        ": heartbeat\n"
        "event: message\n"
        "data: {\"ok\":true}\n"
        "\n");
    REQUIRE(ev.size() == 1);
    REQUIRE(ev[0] == "{\"ok\":true}");
}

TEST_CASE("mcp_sampling: map_params reads camelCase MCP wire shape",
          "[mcp][sampling]")
{
    json params = {
        {"systemPrompt", "You classify news."},
        {"messages",
         {{{"role", "user"},
           {"content", {{"type", "text"}, {"text", "title: strike"}}}}}},
        {"maxTokens", 400},
        {"temperature", 0.1},
    };
    ChatCompletionRequest req;
    std::string err;
    REQUIRE(SamplingCore::map_params(params, /*cap=*/512, &req, &err));
    REQUIRE(err.empty());
    REQUIRE(req.exclusive);
    REQUIRE(req.reasoning_effort == "low");
    REQUIRE(req.max_tokens == 400); // under cap
    REQUIRE(req.temperature == 0.1);
    REQUIRE(req.messages.size() == 2);
    REQUIRE(req.messages[0].role == "system");
    REQUIRE(req.messages[0].content == "You classify news.");
    REQUIRE(req.messages[1].role == "user");
    REQUIRE(req.messages[1].content == "title: strike");
}

TEST_CASE("mcp_sampling: map_params clamps maxTokens to policy cap",
          "[mcp][sampling]")
{
    json params = {
        {"messages", {{{"role", "user"}, {"content", "hi"}}}},
        {"maxTokens", 9999},
    };
    ChatCompletionRequest req;
    std::string err;
    REQUIRE(SamplingCore::map_params(params, /*cap=*/256, &req, &err));
    REQUIRE(req.max_tokens == 256);
}

namespace
{
    std::string sample_request(const std::string &id)
    {
        return json{{"jsonrpc", "2.0"},
                    {"id", id},
                    {"method", "sampling/createMessage"},
                    {"params",
                     {{"messages", {{{"role", "user"}, {"content", "hi"}}}},
                      {"maxTokens", 64}}}}
            .dump();
    }
} // namespace

TEST_CASE("mcp_sampling: an over-limit request queues for the next slot",
          "[mcp][sampling]")
{
    auto llm = std::make_shared<FakeSamplingLlm>();
    SamplingCore::Config config;
    config.max_per_minute = 1;
    config.rate_window = std::chrono::milliseconds(150);
    config.max_queue_wait = std::chrono::milliseconds(2000);
    SamplingCore core(llm, config);

    REQUIRE(json::parse(core.handle(sample_request("a"))).contains("result"));
    const auto started = std::chrono::steady_clock::now();
    const json second = json::parse(core.handle(sample_request("b")));
    const auto waited = std::chrono::steady_clock::now() - started;
    // Served, not refused — after waiting for the first call to age out.
    REQUIRE(second.contains("result"));
    REQUIRE(waited >= std::chrono::milliseconds(100));
    REQUIRE(llm->calls == 2);
}

TEST_CASE("mcp_sampling: a request that would queue too long is refused at once",
          "[mcp][sampling]")
{
    auto llm = std::make_shared<FakeSamplingLlm>();
    SamplingCore::Config config;
    config.max_per_minute = 1;
    config.max_queue_wait = std::chrono::milliseconds(200);
    SamplingCore core(llm, config); // one-minute window

    REQUIRE(json::parse(core.handle(sample_request("a"))).contains("result"));
    const auto started = std::chrono::steady_clock::now();
    const json second = json::parse(core.handle(sample_request("b")));
    const auto waited = std::chrono::steady_clock::now() - started;
    REQUIRE(second["error"]["message"] == "sampling rate limited");
    // The slot frees in ~60 s, past the bound: no point waiting at all.
    REQUIRE(waited < std::chrono::milliseconds(100));
    REQUIRE(llm->calls == 1);
}

TEST_CASE("mcp_sampling: a request the LLM server refuses is invalid params, not an outage",
          "[mcp][sampling]")
{
    auto llm = std::make_shared<FakeSamplingLlm>();
    SamplingCore core(llm, SamplingCore::Config{});

    // Past the context window: this request, every time — y-news stops it.
    llm->status = y_llm_bridge::ChatCompletionStatus::HttpError;
    llm->http_status = 400;
    llm->error_message = "the request exceeds the available context size";
    json reply = json::parse(core.handle(sample_request("a")));
    REQUIRE(reply["error"]["code"] == -32602);
    REQUIRE(reply["error"]["message"] ==
            "the request exceeds the available context size");

    // Model down or overloaded: an outage, retried once the model is back.
    llm->http_status = 500;
    reply = json::parse(core.handle(sample_request("b")));
    REQUIRE(reply["error"]["code"] == -32000);
    llm->status = y_llm_bridge::ChatCompletionStatus::ServerUnreachable;
    llm->http_status = 0;
    reply = json::parse(core.handle(sample_request("c")));
    REQUIRE(reply["error"]["code"] == -32000);
}

TEST_CASE("mcp_sampling: map_params accepts string content and snake_case",
          "[mcp][sampling]")
{
    json params = {
        {"system_prompt", "sys"},
        {"messages", {{{"role", "user"}, {"content", "plain"}}}},
        {"max_tokens", 64},
    };
    ChatCompletionRequest req;
    std::string err;
    REQUIRE(SamplingCore::map_params(params, 512, &req, &err));
    REQUIRE(req.messages[0].content == "sys");
    REQUIRE(req.messages[1].content == "plain");
    REQUIRE(req.max_tokens == 64);
}

TEST_CASE("mcp_sampling: map_params rejects empty messages",
          "[mcp][sampling]")
{
    json params = {{"messages", json::array()}};
    ChatCompletionRequest req;
    std::string err;
    REQUIRE_FALSE(SamplingCore::map_params(params, 512, &req, &err));
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("mcp_sampling: Y responder uses the shared exclusive sampling core",
          "[mcp][sampling][y]")
{
    auto llm = std::make_shared<FakeSamplingLlm>();
    y_llm_bridge::McpServerConfig server;
    server.enabled = true;
    server.transport = "y";
    server.y_server = "ynews";
    server.y_session_id = "00112233445566778899aabbccddeeff";
    server.name_hint = "ynews";
    server.sampling.enabled = true;
    server.sampling.max_tokens = 256;
    y_llm_bridge::McpConfig mcp;
    mcp.servers.push_back(server);
    y_llm_bridge::YSamplingResponder responder(llm, mcp);

    const json request = {
        {"jsonrpc", "2.0"},
        {"id", "sample-1"},
        {"method", "sampling/createMessage"},
        {"params",
         {{"messages", {{{"role", "user"}, {"content", "judge this alert"}}}},
          {"maxTokens", 999}}},
    };
    const json response = json::parse(responder.respond(
        server.y_session_id,
        json{{"server", "ynews"}, {"request", request}}.dump()));
    REQUIRE(response["id"] == "sample-1");
    REQUIRE(response["result"]["content"]["text"] ==
            "contextual judgement");
    REQUIRE(response["result"]["model"] == "fake-model");
    REQUIRE(llm->last_request.exclusive);
    REQUIRE(llm->last_request.max_tokens == 256);
}

TEST_CASE("mcp_sampling: Y responder rejects an alert-session request",
          "[mcp][sampling][y][authorization]")
{
    auto llm = std::make_shared<FakeSamplingLlm>();
    y_llm_bridge::McpServerConfig server;
    server.enabled = true;
    server.transport = "y";
    server.y_server = "ynews";
    server.y_session_id = "00112233445566778899aabbccddeeff";
    server.y_alert_session_id = "ffeeddccbbaa99887766554433221100";
    server.sampling.enabled = true;
    y_llm_bridge::McpConfig mcp;
    mcp.servers.push_back(server);
    y_llm_bridge::YSamplingResponder responder(llm, mcp);

    const json request = {
        {"jsonrpc", "2.0"},
        {"id", "wrong-session"},
        {"method", "sampling/createMessage"},
        {"params",
         {{"messages",
           json::array({{{"role", "user"},
                         {"content", "judge this"}}})}}},
    };
    const json response = json::parse(responder.respond(
        server.y_alert_session_id,
        json{{"server", "ynews"}, {"request", request}}.dump()));

    REQUIRE(response["id"] == "wrong-session");
    REQUIRE(response.contains("error"));
    REQUIRE(response["error"]["message"].get<std::string>().find(
                "unauthorized") != std::string::npos);
    REQUIRE(llm->calls == 0);
}

TEST_CASE("mcp_sampling: mcp.server_request produces one correlated Y reply",
          "[mcp][sampling][y][integration]")
{
    auto llm = std::make_shared<FakeSamplingLlm>();
    y_llm_bridge::McpServerConfig server;
    server.enabled = true;
    server.transport = "y";
    server.y_server = "ynews";
    server.y_session_id =
        "00112233445566778899aabbccddeeff";
    server.sampling.enabled = true;
    y_llm_bridge::McpConfig mcp;
    mcp.servers.push_back(server);
    auto responder =
        std::make_shared<y_llm_bridge::YSamplingResponder>(llm, mcp);

    const std::string session =
        "00112233445566778899aabbccddeeff";
    y_llm_bridge::VaultClient::Config transport_config;
    transport_config.bound_session_ids = {session};
    y_llm_bridge::VaultClient transport(
        std::shared_ptr<y_llm_bridge::PluginClient>{},
        std::move(transport_config));
    transport.set_sampling_responder(responder);

    const json request = {
        {"jsonrpc", "2.0"},
        {"id", "round-trip"},
        {"method", "sampling/createMessage"},
        {"params",
         {{"messages",
           {{{"role", "user"}, {"content", "judge it"}}}}}},
    };
    const std::string payload =
        json{{"server", "ynews"}, {"request", request}}.dump();
    agent::plugin::DeliverEvent deliver;
    deliver.session_id = session;
    deliver.message_id = "daemon-deliver";
    deliver.text =
        json{{"protocol", "y-agent/1"},
             {"message_id", "reverse-request"},
             {"capability", "mcp.server_request"},
             {"content_type", "application/json"},
             {"payload", encode_base64(payload)},
             {"ttl", 120}}
            .dump();

    const auto result = transport.on_vault_deliver(deliver);
    REQUIRE(result.disposition ==
            y_llm_bridge::PluginClient::DeliverDisposition::Reply);
    const json reply = json::parse(result.reply_text);
    REQUIRE(reply["reply_to"] == "reverse-request");
    REQUIRE(reply["capability"] == "mcp.server_request");
    const json response =
        json::parse(decode_base64(reply["payload"].get<std::string>()));
    REQUIRE(response["id"] == "round-trip");
    REQUIRE(response["result"]["content"]["text"] ==
            "contextual judgement");
}

// A Deliver on a bound envelope session is never a user turn. Consuming it is
// what stops a malformed or unrecognised envelope from reaching the skill
// router as if the operator had typed the raw JSON into the chat.
TEST_CASE("mcp_sampling: an unmatched envelope on a bound session is consumed",
          "[mcp][sampling][y]")
{
    const std::string session = "00112233445566778899aabbccddeeff";
    y_llm_bridge::VaultClient::Config transport_config;
    transport_config.bound_session_ids = {session};
    y_llm_bridge::VaultClient transport(
        std::shared_ptr<y_llm_bridge::PluginClient>{},
        std::move(transport_config));

    agent::plugin::DeliverEvent deliver;
    deliver.session_id = session;
    deliver.message_id = "daemon-deliver";
    deliver.text = json{{"protocol", "y-agent/1"},
                        {"message_id", "no-correlation"},
                        {"capability", "custom.unknown"},
                        {"content_type", "application/json"},
                        {"payload", encode_base64("{}")},
                        {"ttl", 60}}
                       .dump();

    REQUIRE(transport.on_vault_deliver(deliver).disposition ==
            y_llm_bridge::PluginClient::DeliverDisposition::Ack);

    // An unbound session still falls through to the normal skill router, so a
    // user turn that lands on the wrong session is not swallowed.
    deliver.session_id = "ffeeddccbbaa99887766554433221100";
    REQUIRE(transport.on_vault_deliver(deliver).disposition ==
            y_llm_bridge::PluginClient::DeliverDisposition::Pass);
}
