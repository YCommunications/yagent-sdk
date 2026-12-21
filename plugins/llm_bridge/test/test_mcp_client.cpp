// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// test_mcp_client — McpClient + McpTool against an in-process stub MCP server.
//
// Spins a minimal HTTP/1.1 server on 127.0.0.1:<ephemeral> that speaks just
// enough Streamable-HTTP MCP for the Analyst's client: it routes JSON-RPC by
// `method` (initialize / notifications/initialized / tools/list / tools/call)
// and echoes the request id. The tests exercise:
//   * the startup handshake + tools/list caching,
//   * a net_status tools/call round-trip through McpTool (structuredContent
//     surfaces to the model),
//   * net_chart's image_b64 being lifted into ToolResult.image_b64 and OUT of
//     the model-visible content,
//   * isError:true → ToolResult.ok == false,
//   * a transport failure (server stopped) → ok == false.
#include "y_llm_bridge/mcp_client.h"
#include "y_llm_bridge/mcp_sampling_receiver.h"
#include "y_llm_bridge/mcp_tool.h"
#include "y_llm_bridge/net_alert_pump.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "test_support.h"

#include "agent/plugin_ipc.h"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
using namespace std::chrono_literals;
using y_llm_bridge::McpClient;
using y_llm_bridge::McpSamplingReceiver;
using y_llm_bridge::McpTool;
using y_llm_bridge::NetAlertPump;

namespace ipc = agent::plugin::ipc;

namespace
{

    // A small base64 blob standing in for a rendered PNG.
    const std::string kFakePng =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk"
        "+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";

    // Build the JSON-RPC response for one request body. Returns the response body
    // string (already serialised). For the id-less initialized notification the
    // caller passes through and we return "" → 202 with empty body.
    std::string handle_rpc(const std::string &req_body)
    {
        json req = json::parse(req_body, nullptr, /*allow_exceptions=*/false);
        if (req.is_discarded() || !req.is_object())
            return "";
        const std::string method = req.value("method", "");
        json id = req.contains("id") ? req["id"] : json(nullptr);

        if (method == "notifications/initialized")
            return ""; // 202, no body

        if (method == "initialize")
        {
            return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"protocolVersion", "2024-11-05"}, {"capabilities", json::object()}, {"instructions", "Persona from the server."}, {"serverInfo", {{"name", "netmon_mcp"}, {"version", "0.1.0"}}}}}}
                .dump();
        }
        if (method == "ping")
        {
            return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}}
                .dump();
        }
        if (method == "tools/list")
        {
            json tools = json::array();
            tools.push_back({{"name", "net_status"},
                             {"description", "Network health snapshot"},
                             {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}});
            tools.push_back({{"name", "net_chart"},
                             {"description", "Render a chart PNG"},
                             {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}});
            tools.push_back({{"name", "net_boom"},
                             {"description", "Always errors"},
                             {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}});
            return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"tools", tools}}}}
                .dump();
        }
        if (method == "tools/call")
        {
            const std::string name = req["params"].value("name", "");
            if (name == "net_status")
            {
                json structured = {{"healthy", 3}, {"total", 3}, {"slow", json::array()}};
                json result = {{"content", json::array({{{"type", "text"},
                                                         {"text", structured.dump()}}})},
                               {"structuredContent", structured}};
                return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump();
            }
            if (name == "net_chart")
            {
                json structured = {{"caption", "Network load over 24h"},
                                   {"image_b64", kFakePng},
                                   {"image_type", "png"}};
                json result = {{"content", json::array({{{"type", "text"},
                                                         {"text", structured.dump()}}})},
                               {"structuredContent", structured}};
                return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump();
            }
            if (name == "net_boom")
            {
                json result = {{"content", json::array({{{"type", "text"},
                                                         {"text", "detector exploded"}}})},
                               {"isError", true}};
                return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump();
            }
            // Unknown tool → JSON-RPC error.
            return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32601}, {"message", "unknown tool"}}}}
                .dump();
        }
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32601}, {"message", "unknown method"}}}}
            .dump();
    }

    struct StubMcpServer
    {
        int listen_fd = -1;
        std::uint16_t port = 0;
        std::thread thread;
        std::atomic<bool> running{false};
        // Per-request artificial processing delay (0 = none). Applied before the
        // response is written so a test can prove that concurrent tool calls
        // overlap: with thread-per-connection handling below, N simultaneous
        // calls each sleeping `delay_ms` complete in ~delay_ms, not N×delay_ms.
        std::atomic<int> delay_ms{0};
        std::atomic<int> get_streams{0};
        std::atomic<int> prime_calls{0};
        std::mutex prime_mu;
        std::condition_variable prime_cv;
        std::mutex conns_mu;
        std::vector<std::thread> conns;

        bool start()
        {
            listen_fd = test_support::tcp_listen_loopback(port, 8);
            if (listen_fd < 0)
                return false;
            running.store(true);
            thread = std::thread([this]
                                 { accept_loop(); });
            return true;
        }

        void stop()
        {
            if (!running.exchange(false))
                return;
            prime_cv.notify_all();
            if (listen_fd >= 0)
            {
                ipc::shutdown_socket(listen_fd);
                ipc::close_socket(listen_fd);
                listen_fd = -1;
            }
            if (thread.joinable())
                thread.join();
            std::vector<std::thread> cs;
            {
                std::lock_guard<std::mutex> lk(conns_mu);
                cs.swap(conns);
            }
            for (auto &t : cs)
                if (t.joinable())
                    t.join();
        }

        std::string url() const
        {
            return "http://127.0.0.1:" + std::to_string(port) + "/mcp";
        }

        bool wait_for_primes(int count, std::chrono::milliseconds timeout)
        {
            std::unique_lock<std::mutex> lock(prime_mu);
            return prime_cv.wait_for(lock, timeout, [this, count]
                                     { return prime_calls.load() >= count; });
        }

        ~StubMcpServer() { stop(); }

    private:
        static std::string read_until(int fd, const std::string &sep)
        {
            std::string buf;
            char c;
            while (true)
            {
                const auto n = ipc::read_some(fd, &c, 1);
                if (n <= 0)
                    return buf;
                buf.push_back(c);
                if (buf.size() >= sep.size() &&
                    buf.compare(buf.size() - sep.size(), sep.size(), sep) == 0)
                    return buf;
            }
        }

        void handle_one(int fd)
        {
            const std::string headers = read_until(fd, "\r\n\r\n");
            if (headers.empty())
                return;
            if (headers.rfind("GET ", 0) == 0)
            {
                const int stream_number = get_streams.fetch_add(1) + 1;
                const std::string response =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: text/event-stream\r\n"
                    "Cache-Control: no-cache\r\n"
                    "Connection: close\r\n\r\n";
                (void)ipc::send_some(fd, response.data(), response.size());
                std::unique_lock<std::mutex> lock(prime_mu);
                prime_cv.wait_for(lock, 2s, [this, stream_number]
                                  { return !running.load() || prime_calls.load() >= stream_number; });
                return;
            }
            std::size_t content_length = 0;
            {
                std::size_t pos = headers.find("\r\n");
                while (pos != std::string::npos)
                {
                    const std::size_t eol = headers.find("\r\n", pos + 2);
                    if (eol == std::string::npos)
                        break;
                    std::string line = headers.substr(pos + 2, eol - (pos + 2));
                    pos = eol;
                    const std::size_t colon = line.find(':');
                    if (colon == std::string::npos)
                        continue;
                    std::string name = line.substr(0, colon);
                    for (auto &ch : name)
                        ch = static_cast<char>(::tolower(ch));
                    if (name == "content-length")
                    {
                        std::string v = line.substr(colon + 1);
                        while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
                            v.erase(v.begin());
                        content_length = static_cast<std::size_t>(std::stoul(v));
                    }
                }
            }
            std::string body;
            body.resize(content_length);
            std::size_t got = 0;
            while (got < content_length)
            {
                const auto n = ipc::read_some(fd, body.data() + got, content_length - got);
                if (n <= 0)
                    break;
                got += static_cast<std::size_t>(n);
            }

            const std::string rpc = handle_rpc(body);
            const json request = json::parse(body, nullptr, false);
            if (request.is_object() && request.value("method", "") == "tools/call" &&
                request["params"].value("name", "") == "net_status")
            {
                prime_calls.fetch_add(1);
                prime_cv.notify_all();
            }
            const bool initialize = request.is_object() &&
                                    request.value("method", "") == "initialize";
            if (const int d = delay_ms.load(); d > 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(d));
            }
            std::string response;
            if (rpc.empty())
            {
                response = "HTTP/1.1 202 Accepted\r\n";
                response += "Content-Length: 0\r\n";
                response += "Connection: close\r\n\r\n";
            }
            else
            {
                response = "HTTP/1.1 200 OK\r\n";
                response += "Content-Type: application/json\r\n";
                if (initialize)
                    response += "Mcp-Session-Id: stub-session\r\n";
                response += "Content-Length: " + std::to_string(rpc.size()) + "\r\n";
                response += "Connection: close\r\n\r\n";
                response += rpc;
            }
            (void)ipc::send_some(fd, response.data(), response.size());
        }

        void accept_loop()
        {
            while (running.load())
            {
                const int fd = ipc::accept_socket(listen_fd);
                if (fd < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return;
                }
                // Handle each connection on its own thread so the stub can serve
                // concurrent clients (real MCP servers do too). Tracked
                // for a clean join in stop().
                std::lock_guard<std::mutex> lk(conns_mu);
                conns.emplace_back([this, fd]
                                   {
                handle_one(fd);
                ipc::close_socket(fd); });
            }
        }
    };

    McpClient::Config cfg_for(const StubMcpServer &srv)
    {
        McpClient::Config c;
        c.url = srv.url();
        c.timeout_seconds = 5;
        return c;
    }

} // namespace

TEST_CASE("mcp_client: handshake + tools/list caches advertised tools",
          "[mcp_client]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());

    McpClient client(cfg_for(srv));
    std::string err;
    REQUIRE(client.start(&err));
    REQUIRE(err.empty());
    REQUIRE(client.started());
    REQUIRE(client.server_name() == "netmon_mcp");
    REQUIRE(client.server_version() == "0.1.0");
    REQUIRE(client.server_instructions() == "Persona from the server.");
    const auto first_session = client.session_headers();
    REQUIRE(first_session.session_id == "stub-session");
    REQUIRE(first_session.generation > 0);

    auto tools = client.tools();
    REQUIRE(tools.size() == 3);
    REQUIRE(tools[0].name == "net_status");
    REQUIRE(tools[1].name == "net_chart");
    REQUIRE_FALSE(tools[0].input_schema_json.empty());

    srv.stop();
}

TEST_CASE("mcp_client: re-handshake advances the session generation",
          "[mcp_client][session]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());
    McpClient client(cfg_for(srv));
    REQUIRE(client.start());
    const auto first = client.session_headers();
    REQUIRE(client.start());
    const auto second = client.session_headers();
    REQUIRE(second.session_id == "stub-session");
    REQUIRE(second.generation > first.generation);
    srv.stop();
}

TEST_CASE("mcp_client: list_tools_probe re-lists over the live session",
          "[mcp_client]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());

    McpClient client(cfg_for(srv));
    std::string err;
    // A probe before the handshake refuses (no session) rather than dialing.
    std::vector<y_llm_bridge::McpToolInfo> probed;
    REQUIRE_FALSE(client.list_tools_probe(&probed, &err));
    REQUIRE(err == "not_started");

    REQUIRE(client.start(&err));
    probed.clear();
    REQUIRE(client.list_tools_probe(&probed, &err));
    REQUIRE(err.empty());
    // Same surface the handshake cached — read-only, no re-initialize needed.
    REQUIRE(probed.size() == 3);
    REQUIRE(probed[0].name == "net_status");

    // When the server drops, the probe fails cleanly (no throw, no re-handshake).
    srv.stop();
    REQUIRE_FALSE(client.list_tools_probe(&probed, &err));
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("mcp_client: ping uses the initialized session and reports failure",
          "[mcp_client][ping]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());

    McpClient client(cfg_for(srv));
    std::string err;
    REQUIRE_FALSE(client.ping(&err));
    REQUIRE_FALSE(err.empty());
    REQUIRE(client.start(&err));
    REQUIRE(client.ping(&err));
    REQUIRE(err.empty());

    srv.stop();
    REQUIRE_FALSE(client.ping(&err));
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("mcp_client: concurrent ensure_started() handshakes are serialised",
          "[mcp_client]")
{
    // Many lanes racing into ensure_started() on ONE shared client must not
    // deadlock, must all end up started, and must converge on a single cached
    // tool list — the double-checked handshake_mu_ path. (Under ThreadSanitizer
    // this also guards against the session_id_ reset tearing against a reader.)
    StubMcpServer srv;
    REQUIRE(srv.start());

    McpClient client(cfg_for(srv));

    constexpr int kLanes = 8;
    std::vector<std::thread> lanes;
    std::atomic<int> ok{0};
    std::atomic<bool> go{false};
    for (int i = 0; i < kLanes; ++i)
    {
        lanes.emplace_back([&]
                           {
            while (!go.load()) std::this_thread::yield();   // line them up
            if (client.ensure_started()) ok.fetch_add(1); });
    }
    go.store(true);
    for (auto &t : lanes)
        t.join();

    REQUIRE(ok.load() == kLanes);
    REQUIRE(client.started());
    REQUIRE(client.tools().size() == 3);

    srv.stop();
}

TEST_CASE("mcp_client: concurrent tool calls run in parallel, not serialised",
          "[mcp_client]")
{
    // Regression: call_raw() used to hold call_mu_ across the blocking HTTP
    // transfer, so every session's tool calls serialised through one lock — a
    // single slow/long-polling call would starve all other sessions' Analyst
    // turns (the reported "only one client gets a reply" bug). The lock now
    // only guards session_id_/protocol_version_, so N simultaneous calls
    // complete in ~one delay, not N×delay.
    StubMcpServer srv;
    REQUIRE(srv.start());
    srv.delay_ms.store(300); // each tool call takes ~300ms server-side

    McpClient client(cfg_for(srv));
    REQUIRE(client.start()); // handshake up front (delayed but fine)

    constexpr int kLanes = 4;
    std::vector<std::thread> lanes;
    std::atomic<int> ok{0};
    std::atomic<bool> go{false};
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kLanes; ++i)
    {
        lanes.emplace_back([&]
                           {
            while (!go.load()) std::this_thread::yield();   // line them up
            auto r = client.call_tool("net_status", "{}", 5s);
            if (r.ok) ok.fetch_add(1); });
    }
    go.store(true);
    for (auto &t : lanes)
        t.join();
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    REQUIRE(ok.load() == kLanes);
    // Serialised, 4×300ms = 1200ms. In parallel they overlap at ~300ms; allow
    // generous headroom for scheduling but stay well under the serial bound.
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
    REQUIRE(ms < std::chrono::milliseconds(900));

    srv.stop();
}

TEST_CASE("mcp_client: start fails cleanly when server is down",
          "[mcp_client]")
{
    // Bind+close to grab a port nobody is listening on.
    StubMcpServer srv;
    REQUIRE(srv.start());
    const std::string url = srv.url();
    srv.stop();

    McpClient::Config c;
    c.url = url;
    c.timeout_seconds = 1;
    McpClient client(std::move(c));
    std::string err;
    REQUIRE_FALSE(client.start(&err));
    REQUIRE_FALSE(err.empty());
    REQUIRE_FALSE(client.started());
}

TEST_CASE("mcp_tool: net_status round-trips structured content to the model",
          "[mcp_client]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());

    auto client = std::make_shared<McpClient>(cfg_for(srv));
    REQUIRE(client->start());

    auto tools = y_llm_bridge::make_mcp_tools(client, 5, 8 * 1024);
    REQUIRE(tools.size() == 3);

    // Find net_status.
    y_llm_bridge::AgentTool *status = nullptr;
    for (auto &t : tools)
        if (t->name() == "net_status")
            status = t.get();
    REQUIRE(status != nullptr);
    REQUIRE(status->description() == "Network health snapshot");

    auto res = status->invoke("{}");
    REQUIRE(res.ok);
    REQUIRE(res.image_b64.empty());
    auto parsed = json::parse(res.content, nullptr, false);
    REQUIRE_FALSE(parsed.is_discarded());
    REQUIRE(parsed["healthy"] == 3);
    REQUIRE(parsed["total"] == 3);

    srv.stop();
}

TEST_CASE("mcp_tool: net_chart lifts image_b64 out of model content",
          "[mcp_client]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());

    auto client = std::make_shared<McpClient>(cfg_for(srv));
    REQUIRE(client->start());
    auto tools = y_llm_bridge::make_mcp_tools(client, 5, 8 * 1024);

    y_llm_bridge::AgentTool *chart = nullptr;
    for (auto &t : tools)
        if (t->name() == "net_chart")
            chart = t.get();
    REQUIRE(chart != nullptr);

    auto res = chart->invoke("{\"kind\":\"load\",\"window\":\"24h\"}");
    REQUIRE(res.ok);
    // Image rode out-of-band.
    REQUIRE(res.image_b64 == kFakePng);
    REQUIRE(res.image_type == "png");
    // The big base64 blob must NOT be in the model-visible content.
    REQUIRE(res.content.find(kFakePng) == std::string::npos);
    // But the caption is preserved for the model to narrate.
    REQUIRE(res.content.find("Network load over 24h") != std::string::npos);

    srv.stop();
}

TEST_CASE("mcp_tool: isError result marks the tool call failed",
          "[mcp_client]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());

    auto client = std::make_shared<McpClient>(cfg_for(srv));
    REQUIRE(client->start());
    auto tools = y_llm_bridge::make_mcp_tools(client, 5, 8 * 1024);

    y_llm_bridge::AgentTool *boom = nullptr;
    for (auto &t : tools)
        if (t->name() == "net_boom")
            boom = t.get();
    REQUIRE(boom != nullptr);

    auto res = boom->invoke("{}");
    REQUIRE_FALSE(res.ok);
    REQUIRE_FALSE(res.error_message.empty());

    srv.stop();
}

TEST_CASE("mcp_tool: transport failure surfaces as a tool error",
          "[mcp_client]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());
    auto client = std::make_shared<McpClient>(cfg_for(srv));
    REQUIRE(client->start());
    auto tools = y_llm_bridge::make_mcp_tools(client, 1, 8 * 1024);
    srv.stop(); // server gone — next call must fail, not hang forever

    y_llm_bridge::AgentTool *status = nullptr;
    for (auto &t : tools)
        if (t->name() == "net_status")
            status = t.get();
    REQUIRE(status != nullptr);

    auto res = status->invoke("{}");
    REQUIRE_FALSE(res.ok);
    REQUIRE_FALSE(res.error_message.empty());
}

TEST_CASE("mcp_sampling: every SSE reconnect primes the server session",
          "[mcp_client][sampling][reconnect]")
{
    StubMcpServer srv;
    REQUIRE(srv.start());
    auto config = cfg_for(srv);
    config.sampling_enabled = true;
    auto client = std::make_shared<McpClient>(config);
    REQUIRE(client->start());

    auto llm = std::make_shared<y_llm_bridge::LlmClient>(
        y_llm_bridge::LlmServerConfig{});
    McpSamplingReceiver::Config receiver_config;
    receiver_config.prime_tool = "net_status";
    receiver_config.prime_timeout_seconds = 1;
    receiver_config.reconnect_backoff_seconds = 1;
    McpSamplingReceiver receiver(client, llm, std::move(receiver_config));

    REQUIRE(receiver.start());
    REQUIRE(srv.wait_for_primes(2, 5s));
    receiver.stop();
    CHECK(srv.get_streams.load() >= 2);
    CHECK(srv.prime_calls.load() >= 2);
}

// --- inject_session_id: bridge lane fills a session-scoped tool's session_id ---

TEST_CASE("inject_session_id: fills session_id only when the schema declares it")
{
    using y_llm_bridge::inject_session_id;
    const std::string scoped =
        R"({"type":"object","properties":{"action":{"type":"string"},)"
        R"("session_id":{"type":"string"}}})";
    const std::string unscoped =
        R"({"type":"object","properties":{"topic":{"type":"string"}}})";

    // Schema opts in → session_id is injected into the args object.
    auto out = nlohmann::json::parse(
        inject_session_id(scoped, R"({"action":"list"})", "sess-A"));
    REQUIRE(out["action"] == "list");
    REQUIRE(out["session_id"] == "sess-A");

    // A model-supplied session_id is overwritten with the trusted lane value.
    auto spoofed = nlohmann::json::parse(inject_session_id(
        scoped, R"({"action":"list","session_id":"attacker"})", "sess-A"));
    REQUIRE(spoofed["session_id"] == "sess-A");

    // Schema without session_id → args pass through untouched.
    REQUIRE(inject_session_id(unscoped, R"({"topic":"world"})", "sess-A") == R"({"topic":"world"})");

    // Empty session id → no-op (nothing to inject).
    REQUIRE(inject_session_id(scoped, R"({"action":"list"})", "") == R"({"action":"list"})");

    // Empty/garbage args with an opted-in schema still yields a valid object.
    auto fromEmpty = nlohmann::json::parse(
        inject_session_id(scoped, "", "sess-A"));
    REQUIRE(fromEmpty["session_id"] == "sess-A");
}

TEST_CASE("mcp_tool: alert changes require a configured recipient session")
{
    const std::string configured = "00112233445566778899aabbccddeeff";
    const std::string unconfigured = "ffeeddccbbaa99887766554433221100";
    NetAlertPump::Config pump_config;
    pump_config.session_ids = {configured};
    auto pump = std::make_shared<NetAlertPump>(nullptr, nullptr, nullptr,
                                               std::move(pump_config));
    const std::string schema =
        R"({"type":"object","properties":{"action":{"type":"string"},)"
        R"("session_id":{"type":"string"}}})";

    McpTool news_watch({"news_watch", "Manage watches", schema}, nullptr, 30,
                       8192, "ynews", pump);
    auto denied = news_watch.invoke_for_session(
        unconfigured, R"({"action":"add","subject":"markets"})");
    REQUIRE_FALSE(denied.ok);
    REQUIRE(denied.error_message.find("not configured for ynews alerts") !=
            std::string::npos);
    REQUIRE(denied.error_message.find("alert_session_ids") != std::string::npos);

    McpTool net_prefs({"net_alert_prefs", "Manage network alerts", schema},
                      nullptr, 30, 8192, "netmon", pump);
    denied = net_prefs.invoke_for_session(
        unconfigured, R"({"action":"enable","alert_types":["rtt_spike"]})");
    REQUIRE_FALSE(denied.ok);
    REQUIRE(denied.error_message.find("not configured for netmon alerts") !=
            std::string::npos);

    auto allowed = news_watch.invoke_for_session(configured,
                                                 R"({"action":"list"})");
    REQUIRE_FALSE(allowed.ok);
    REQUIRE(allowed.error_message == "ynews client not configured");

    McpTool ordinary({"profile", "Session profile", schema}, nullptr, 30, 8192,
                     "ynews", pump);
    auto unaffected = ordinary.invoke_for_session(unconfigured, R"({})");
    REQUIRE(unaffected.error_message == "ynews client not configured");
}
