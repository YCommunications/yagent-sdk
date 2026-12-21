// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// C — mcp.call handler tests. Spawns the mcp_stub_server (stdio transport)
// and exercises the McpServerManager + McpCallHandler + wrappers:
//
//   * Passthrough fidelity: tools/list + tools/call round-trip verbatim.
//   * Denied tool → JSON-RPC error, request never reaches the server.
//   * Envelope allowed_tools narrowing.
//   * Oversize result → JSON-RPC error, not a truncated body.
//   * Cancellation aborts an in-flight slow call.
//   * Unknown server → JSON-RPC error.
//   * /tools and /call wrappers.
#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/capability_handler.h"
#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/mcp_client.h"
#include "y_agent_receptacle/mcp_handler.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent/plugin_ipc.h"
#include "test_support.h"

#include "y_agent_receptacle/handlers_dir.h"

#include <cstdlib>
#include <filesystem>
#include <map>

namespace recept = y_agent_receptacle;
namespace ipc = agent::plugin::ipc;
using json = nlohmann::json;

#ifndef MCP_STUB_SERVER_PATH
#error "MCP_STUB_SERVER_PATH must be defined by the build"
#endif

namespace
{

    recept::McpConfig make_config(std::vector<std::string> allowlist = {},
                                  std::vector<std::string> denylist = {},
                                  std::size_t max_result = 1024 * 1024)
    {
        recept::McpServerConfig s;
        s.name = "stub";
        s.transport = "stdio";
        s.command = {MCP_STUB_SERVER_PATH};
        s.tool_allowlist = std::move(allowlist);
        s.tool_denylist = std::move(denylist);

        recept::McpConfig cfg;
        cfg.enabled = true;
        cfg.servers = {std::move(s)};
        cfg.default_server = "stub";
        cfg.call_timeout = std::chrono::seconds(10);
        cfg.max_result_bytes = max_result;
        return cfg;
    }

    recept::Envelope make_envelope(const std::string &capability,
                                   const std::string &payload_text,
                                   std::vector<std::string> allowed_tools = {})
    {
        recept::Envelope e;
        e.protocol = std::string(recept::kProtocol);
        e.message_id = "m1";
        e.capability = capability;
        e.content_type = std::string(recept::kContentTypeJson);
        e.payload.assign(payload_text.begin(), payload_text.end());
        if (!allowed_tools.empty())
        {
            e.policy.present = true;
            e.policy.allowed_tools = std::move(allowed_tools);
        }
        return e;
    }

    std::string payload_str(const recept::CapabilityResult &r)
    {
        return std::string(r.payload.begin(), r.payload.end());
    }

    struct HttpReply
    {
        int status = 200;
        std::string body;
    };

    class HttpStub
    {
    public:
        explicit HttpStub(std::vector<HttpReply> replies)
            : replies_(std::move(replies))
        {
            // 127.0.0.1, a port the system picks.
            listen_fd_ = test_support::tcp_listen_loopback(port_, 8);
            REQUIRE(listen_fd_ >= 0);
            worker_ = std::thread([this]
                                  { serve(); });
        }

        ~HttpStub()
        {
            if (listen_fd_ >= 0)
            {
                ipc::shutdown_socket(listen_fd_);
                ipc::close_socket(listen_fd_);
                listen_fd_ = -1;
            }
            if (worker_.joinable())
                worker_.join();
        }

        std::string url() const
        {
            return "http://127.0.0.1:" + std::to_string(port_) + "/mcp";
        }

    private:
        void serve()
        {
            for (const auto &reply : replies_)
            {
                const int fd = ipc::accept_socket(listen_fd_);
                if (fd < 0)
                    return;
                ipc::disable_sigpipe(fd);
                drain_request(fd);
                const std::string status_text =
                    reply.status == 202 ? "202 Accepted" : "200 OK";
                const std::string headers =
                    "HTTP/1.1 " + status_text + "\r\n"
                                                "Content-Type: application/json\r\n"
                                                "Content-Length: " +
                    std::to_string(reply.body.size()) + "\r\n"
                                                        "Connection: close\r\n\r\n";
                write_all(fd, headers);
                write_all(fd, reply.body);
                ipc::close_socket(fd);
            }
        }

        static void drain_request(int fd)
        {
            std::string request;
            char buf[1024];
            std::size_t content_length = 0;
            std::size_t header_end = std::string::npos;
            for (;;)
            {
                const std::ptrdiff_t n = ipc::read_some(fd, buf, sizeof(buf));
                if (n <= 0)
                    return;
                request.append(buf, static_cast<std::size_t>(n));
                header_end = request.find("\r\n\r\n");
                if (header_end == std::string::npos)
                    continue;
                const auto pos = request.find("Content-Length:");
                if (pos != std::string::npos)
                {
                    const auto value = pos + std::strlen("Content-Length:");
                    content_length = static_cast<std::size_t>(
                        std::stoul(request.substr(value)));
                }
                if (request.size() >= header_end + 4 + content_length)
                    return;
            }
        }

        static void write_all(int fd, const std::string &s)
        {
            std::size_t off = 0;
            while (off < s.size())
            {
                const std::ptrdiff_t n = ipc::send_some(fd, s.data() + off, s.size() - off);
                if (n <= 0)
                    return;
                off += static_cast<std::size_t>(n);
            }
        }

        int listen_fd_ = -1;
        std::uint16_t port_ = 0;
        std::vector<HttpReply> replies_;
        std::thread worker_;
    };

    // Thread-per-connection HTTP stub for the concurrency test. Branches on a
    // test-only params marker instead of the transport-namespaced JSON-RPC id,
    // and holds the "slow" reply until the "fast" request has been served (or a 4 s
    // cap). The slow reply carries {"gated": <bool>} so the test can assert the
    // fast call really overtook it — under the old whole-call lock the fast POST
    // could not start until the slow one returned, and the slow reply came back
    // gated:true.
    class ConcurrentHttpStub
    {
    public:
        ConcurrentHttpStub()
        {
            // 127.0.0.1, a port the system picks.
            listen_fd_ = test_support::tcp_listen_loopback(port_, 8);
            REQUIRE(listen_fd_ >= 0);
            acceptor_ = std::thread([this]
                                    { accept_loop(); });
        }

        ~ConcurrentHttpStub()
        {
            if (listen_fd_ >= 0)
            {
                ipc::shutdown_socket(listen_fd_);
                ipc::close_socket(listen_fd_);
                listen_fd_ = -1;
            }
            if (acceptor_.joinable())
                acceptor_.join();
            for (auto &t : handlers_)
                if (t.joinable())
                    t.join();
        }

        std::string url() const
        {
            return "http://127.0.0.1:" + std::to_string(port_) + "/mcp";
        }

        // Blocks until the "slow" request has been READ by the stub (so the
        // test knows the slow call is in flight before issuing the fast one).
        void wait_slow_in_flight()
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this]
                     { return slow_arrived_; });
        }

    private:
        void accept_loop()
        {
            for (;;)
            {
                const int fd = ipc::accept_socket(listen_fd_);
                if (fd < 0)
                    return;
                ipc::disable_sigpipe(fd);
                std::lock_guard<std::mutex> lk(mu_);
                handlers_.emplace_back([this, fd]
                                       { handle(fd); });
            }
        }

        void handle(int fd)
        {
            const std::string request = read_request(fd);
            const auto body_start = request.find("\r\n\r\n");
            const json rpc = body_start == std::string::npos
                                 ? json()
                                 : json::parse(request.substr(body_start + 4), nullptr, false);
            const std::string marker =
                rpc.is_object() && rpc.contains("params") &&
                        rpc["params"].is_object()
                    ? rpc["params"].value("test_marker", std::string{})
                    : std::string{};
            std::string body;
            int status = 200;
            if (request.find("recept-init") != std::string::npos)
            {
                body = json{{"jsonrpc", "2.0"}, {"id", "recept-init"}, {"result", {{"protocolVersion", "2024-11-05"}, {"capabilities", json::object()}, {"serverInfo", {{"name", "concurrent-stub"}, {"version", "0"}}}}}}.dump();
            }
            else if (request.find("notifications/initialized") != std::string::npos)
            {
                status = 202;
            }
            else if (request.find("recept-tools") != std::string::npos)
            {
                body = json{{"jsonrpc", "2.0"}, {"id", "recept-tools"}, {"result", {{"tools", json::array()}}}}.dump();
            }
            else if (marker == "fast")
            {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    fast_served_ = true;
                }
                cv_.notify_all();
                body = json{{"jsonrpc", "2.0"}, {"id", rpc["id"]}, {"result", json::object()}}.dump();
            }
            else if (marker == "slow")
            {
                bool gated;
                {
                    std::unique_lock<std::mutex> lk(mu_);
                    slow_arrived_ = true;
                    cv_.notify_all();
                    // Under concurrent call_raw the fast call lands well within
                    // the cap; under the old whole-call lock it can't even start
                    // until we give up here.
                    gated = !cv_.wait_for(lk, std::chrono::seconds(4),
                                          [this]
                                          { return fast_served_; });
                }
                body = json{{"jsonrpc", "2.0"}, {"id", rpc["id"]}, {"result", {{"gated", gated}}}}.dump();
            }
            else
            {
                body = json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32600}, {"message", "unexpected request"}}}}.dump();
            }
            const std::string headers =
                "HTTP/1.1 " + std::string(status == 202 ? "202 Accepted" : "200 OK") + "\r\n"
                                                                                       "Content-Type: application/json\r\n"
                                                                                       "Content-Length: " +
                std::to_string(body.size()) + "\r\n"
                                              "Connection: close\r\n\r\n";
            write_all(fd, headers);
            write_all(fd, body);
            ipc::close_socket(fd);
        }

        static std::string read_request(int fd)
        {
            std::string request;
            char buf[1024];
            std::size_t content_length = 0;
            std::size_t header_end = std::string::npos;
            for (;;)
            {
                const std::ptrdiff_t n = ipc::read_some(fd, buf, sizeof(buf));
                if (n <= 0)
                    return request;
                request.append(buf, static_cast<std::size_t>(n));
                header_end = request.find("\r\n\r\n");
                if (header_end == std::string::npos)
                    continue;
                const auto pos = request.find("Content-Length:");
                if (pos != std::string::npos)
                {
                    const auto value = pos + std::strlen("Content-Length:");
                    content_length = static_cast<std::size_t>(
                        std::stoul(request.substr(value)));
                }
                if (request.size() >= header_end + 4 + content_length)
                    return request;
            }
        }

        static void write_all(int fd, const std::string &s)
        {
            std::size_t off = 0;
            while (off < s.size())
            {
                const std::ptrdiff_t n = ipc::send_some(fd, s.data() + off, s.size() - off);
                if (n <= 0)
                    return;
                off += static_cast<std::size_t>(n);
            }
        }

        int listen_fd_ = -1;
        std::uint16_t port_ = 0;
        std::thread acceptor_;
        std::mutex mu_;
        std::condition_variable cv_;
        std::vector<std::thread> handlers_;
        bool slow_arrived_ = false;
        bool fast_served_ = false;
    };

} // namespace

TEST_CASE("mcp client stdio handshake caches tools", "[mcp][stdio]")
{
    auto client = recept::make_mcp_client(make_config().servers.front());
    REQUIRE(client);
    std::string err;
    REQUIRE(client->start(&err));
    const auto tools = client->tools();
    REQUIRE(tools.size() == 4);
    REQUIRE(client->server_name() == "mcp-stub");
    REQUIRE(client->server_version() == "0.0.1");
    REQUIRE(client->server_instructions() ==
            "Use the stub tools carefully.");
    REQUIRE(client->protocol_version() == "2024-11-05");
    bool found_read = false;
    for (const auto &t : tools)
        if (t.name == "read_file")
            found_read = true;
    REQUIRE(found_read);
    client->shutdown();
}

#ifndef _WIN32
TEST_CASE("mcp client searches the handler's configured PATH", "[mcp][stdio]")
{
    auto config = make_config().servers.front();
    const std::filesystem::path stub(MCP_STUB_SERVER_PATH);
    config.command = {stub.filename().string()};
    config.env = {"PATH=" + stub.parent_path().string()};
    auto client = recept::make_mcp_client(config);
    REQUIRE(client);
    std::string err;
    REQUIRE(client->start(&err));
    CHECK(client->server_name() == "mcp-stub");
    client->shutdown();
}
#endif

TEST_CASE("mcp.call terminates initialize from cached upstream metadata",
          "[mcp][handshake]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(make_config());
    recept::McpCallHandler handler(mgr);

    const json req = {
        {"jsonrpc", "2.0"},
        {"id", "peer-init"},
        {"method", "initialize"},
        {"params",
         {{"protocolVersion", "2024-11-05"},
          {"capabilities", json::object()},
          {"clientInfo", {{"name", "peer"}, {"version", "1"}}}}},
    };
    const auto result =
        handler.handle(make_envelope("mcp.call", req.dump()), {});

    REQUIRE_FALSE(result.is_error);
    const json response = json::parse(payload_str(result));
    REQUIRE(response["id"] == "peer-init");
    REQUIRE(response["result"]["protocolVersion"] == "2024-11-05");
    REQUIRE(response["result"]["serverInfo"]["name"] == "mcp-stub");
    REQUIRE(response["result"]["serverInfo"]["version"] == "0.0.1");
    REQUIRE(response["result"]["instructions"] ==
            "Use the stub tools carefully.");
    REQUIRE(response["result"]["capabilities"].contains("tools"));
    mgr->shutdown_all();
}

TEST_CASE("mcp.call absorbs the peer initialized notification",
          "[mcp][handshake]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(make_config());
    recept::McpCallHandler handler(mgr);
    const json req = {{"jsonrpc", "2.0"},
                      {"method", "notifications/initialized"}};

    const auto result =
        handler.handle(make_envelope("mcp.call", req.dump()), {});
    REQUIRE_FALSE(result.is_error);
    REQUIRE(result.payload.empty());
    mgr->shutdown_all();
}

TEST_CASE("mcp.call forwards ping to the upstream session",
          "[mcp][handshake][health]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(make_config());
    REQUIRE(mgr->start_all() == 1);
    recept::McpCallHandler handler(mgr);
    const json req = {
        {"jsonrpc", "2.0"}, {"id", "health"}, {"method", "ping"}};

    const auto result =
        handler.handle(make_envelope("mcp.call", req.dump()), {});
    REQUIRE_FALSE(result.is_error);
    const json response = json::parse(payload_str(result));
    REQUIRE(response["id"] == "health");
    REQUIRE(response["result"].is_object());
    mgr->shutdown_all();
}

TEST_CASE("mcp.call initialize fails when the upstream cannot start",
          "[mcp][handshake][health]")
{
    auto config = make_config();
    config.servers.front().command = {"/definitely/missing/mcp-server"};
    auto mgr =
        std::make_shared<recept::McpServerManager>(std::move(config));
    recept::McpCallHandler handler(mgr);
    const json req = {
        {"jsonrpc", "2.0"}, {"id", 9}, {"method", "initialize"}};

    const auto result =
        handler.handle(make_envelope("mcp.call", req.dump()), {});
    REQUIRE(result.is_error);
    const json response = json::parse(payload_str(result));
    REQUIRE(response["id"] == 9);
    REQUIRE(response["error"]["message"]
                .get<std::string>()
                .find("unavailable") != std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("mcp client HTTP rejects mismatched JSON-RPC ids", "[mcp][http]")
{
    json init = {
        {"jsonrpc", "2.0"},
        {"id", "recept-init"},
        {"result", {{"protocolVersion", "2024-11-05"}, {"capabilities", json::object()}, {"serverInfo", {{"name", "http-stub"}, {"version", "0"}}}}},
    };
    json tools = {{"jsonrpc", "2.0"},
                  {"id", "recept-tools"},
                  {"result", {{"tools", json::array()}}}};
    json mismatch = {{"jsonrpc", "2.0"},
                     {"id", "wrong-id"},
                     {"result", json::object()}};
    HttpStub stub({
        {200, init.dump()},
        {202, ""},
        {200, tools.dump()},
        {200, mismatch.dump()},
    });

    recept::McpServerConfig s;
    s.name = "http";
    s.transport = "http";
    s.url = stub.url();
    auto client = recept::make_mcp_client(s);
    REQUIRE(client);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    json req = {{"jsonrpc", "2.0"},
                {"id", "expected-id"},
                {"method", "tools/list"}};
    const auto r = client->call_raw(req.dump(), std::chrono::seconds(5),
                                    cancel, 1024 * 1024);
    REQUIRE(r.status == recept::McpStatus::BadResponse);
    REQUIRE(r.error_message.find("mismatched") != std::string::npos);
    client->shutdown();
}

TEST_CASE("mcp client HTTP calls overlap: a fast call is not gated behind "
          "a slow one",
          "[mcp][http][concurrency]")
{
    ConcurrentHttpStub stub;

    recept::McpServerConfig s;
    s.name = "http";
    s.transport = "http";
    s.url = stub.url();
    auto client = recept::make_mcp_client(s);
    REQUIRE(client);

    // Handshake up front so both calls below skip the start path.
    std::string err;
    REQUIRE(client->start(&err));

    auto cancel = std::make_shared<std::atomic<bool>>(false);
    recept::McpResponse slow_r;
    std::thread slow_t([&]
                       {
        json req = {{"jsonrpc", "2.0"}, {"id", "slow"},
                    {"method", "tools/list"},
                    {"params", {{"test_marker", "slow"}}}};
        slow_r = client->call_raw(req.dump(), std::chrono::seconds(10),
                                  cancel, 1024 * 1024); });
    // Only issue the fast call once the slow one is provably in flight
    // (its request has been read by the stub).
    stub.wait_slow_in_flight();
    json fast_req = {{"jsonrpc", "2.0"}, {"id", "fast"}, {"method", "tools/list"}, {"params", {{"test_marker", "fast"}}}};
    const auto fast_r = client->call_raw(fast_req.dump(),
                                         std::chrono::seconds(10),
                                         cancel, 1024 * 1024);
    slow_t.join();

    REQUIRE(fast_r.ok());
    REQUIRE(slow_r.ok());
    // The stub only releases the slow reply once the fast request has been
    // served; gated=true would mean the fast POST couldn't start while the
    // slow one was in flight — i.e. the old whole-call serialisation.
    const json slow_body = json::parse(slow_r.raw_json);
    REQUIRE(slow_body["result"]["gated"].get<bool>() == false);
    client->shutdown();
}

TEST_CASE("mcp.call passes a tools/call through verbatim", "[mcp][passthrough]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(make_config());
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 42},
                {"method", "tools/call"},
                {"params", {{"name", "read_file"}, {"arguments", {{"path", "/tmp/x"}}}}}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    ctx.session_id = "s1";
    const auto r = handler.handle(env, ctx);

    REQUIRE_FALSE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp["id"] == 42); // id preserved
    REQUIRE(resp["result"]["content"][0]["text"] == "called read_file");
    mgr->shutdown_all();
}

TEST_CASE("mcp.call denies a denylisted tool without reaching the server",
          "[mcp][allowlist]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(
        make_config(/*allow=*/{}, /*deny=*/{"write_file"}));
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 7},
                {"method", "tools/call"},
                {"params", {{"name", "write_file"}, {"arguments", json::object()}}}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    ctx.session_id = "s1";
    const auto r = handler.handle(env, ctx);

    REQUIRE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp.contains("error"));
    REQUIRE(resp["id"] == 7);
    // The denial must NOT carry the server's "called write_file" text.
    REQUIRE(resp["error"]["message"].get<std::string>().find("denylist") !=
            std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("mcp.call honours an allowlist", "[mcp][allowlist]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(
        make_config(/*allow=*/{"read_file"}));
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", {{"name", "write_file"}, {"arguments", json::object()}}}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);
    REQUIRE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp["error"]["message"].get<std::string>().find("allowlist") !=
            std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("envelope allowed_tools can only narrow", "[mcp][allowlist]")
{
    // Server allows read_file + write_file; envelope narrows to read_file.
    auto mgr = std::make_shared<recept::McpServerManager>(
        make_config(/*allow=*/{"read_file", "write_file"}));
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", {{"name", "write_file"}, {"arguments", json::object()}}}};
    const auto env = make_envelope("mcp.call", req.dump(), {"read_file"});
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);
    REQUIRE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp["error"]["message"].get<std::string>().find("narrow") !=
            std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("mcp.call filters tools/list by server policy", "[mcp][allowlist]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(
        make_config(/*allow=*/{"read_file"}));
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", "list-1"},
                {"method", "tools/list"}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);

    REQUIRE_FALSE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp["id"] == "list-1");
    REQUIRE(resp["result"]["tools"].size() == 1);
    REQUIRE(resp["result"]["tools"][0]["name"] == "read_file");
    mgr->shutdown_all();
}

TEST_CASE("mcp.call caps oversize results", "[mcp][cap]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(
        make_config(/*allow=*/{}, /*deny=*/{}, /*max_result=*/1024));
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", {{"name", "big"}, {"arguments", json::object()}}}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);
    REQUIRE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp["error"]["message"].get<std::string>().find("max_result_bytes") !=
            std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("mcp.call cancellation aborts a slow call", "[mcp][cancel]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(make_config());
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", {{"name", "slow"}, {"arguments", json::object()}}}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    ctx.cancel = std::make_shared<std::atomic<bool>>(false);

    std::thread canceller([&]
                          {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        ctx.cancel->store(true); });
    const auto start = std::chrono::steady_clock::now();
    const auto r = handler.handle(env, ctx);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    canceller.join();

    REQUIRE(r.is_error);
    REQUIRE(elapsed < std::chrono::seconds(5)); // did not wait the full 10s
    mgr->shutdown_all();
}

TEST_CASE("mcp.call rejects an unknown server", "[mcp][server]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(make_config());
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"server", "does-not-exist"},
                {"method", "tools/list"}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);
    REQUIRE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp["error"]["message"].get<std::string>().find("unknown mcp server") !=
            std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("mcp.call denies non-tools methods", "[mcp][method-allowlist]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(make_config());
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "resources/list"},
                {"params", json::object()}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);
    REQUIRE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp["error"]["message"].get<std::string>().find("not permitted") !=
            std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("mcp.call enforces global_tool_ceiling", "[mcp][allowlist][ceiling]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(
        make_config(/*allow=*/{})); // empty per-server allowlist
    mgr->set_global_tool_ceiling({"read_file"});
    mgr->start_all();
    recept::McpCallHandler handler(mgr);

    json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", {{"name", "write_file"}, {"arguments", json::object()}}}};
    const auto env = make_envelope("mcp.call", req.dump());
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);
    REQUIRE(r.is_error);
    json resp = json::parse(payload_str(r));
    REQUIRE(resp["error"]["message"].get<std::string>().find(
                "global_tool_ceiling") != std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("tools wrapper (/tools) lists tools as text", "[mcp][wrapper]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(
        make_config(/*allow=*/{"read_file"}));
    mgr->start_all();
    recept::McpToolsHandler handler(mgr);

    const auto env = make_envelope("tools", "");
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);
    REQUIRE_FALSE(r.is_error);
    const std::string text = payload_str(r);
    REQUIRE(text.find("read_file") != std::string::npos);
    REQUIRE(text.find("write_file") == std::string::npos);
    mgr->shutdown_all();
}

TEST_CASE("call wrapper (/call) invokes a tool and returns text", "[mcp][wrapper]")
{
    auto mgr = std::make_shared<recept::McpServerManager>(make_config());
    mgr->start_all();
    recept::McpCallToolHandler handler(mgr);

    const auto env = make_envelope("call", R"(read_file {"path":"/tmp/y"})");
    recept::CallContext ctx;
    const auto r = handler.handle(env, ctx);
    REQUIRE_FALSE(r.is_error);
    REQUIRE(payload_str(r) == "called read_file");
    mgr->shutdown_all();
}

// Hidden: a real Python handler, the way an operator installs one — a link in
// handlers.d/, its handler.json, ${PYTHON} resolved to the handler's own venv
// — driven over stdio through mcp.call. Covers what the C++ stub cannot: a
// Python interpreter's start-up and text-mode stdout (CRLF on Windows), a
// venv launcher, and the child (and, on Windows, its job) going away on
// shutdown. Replay mode keeps it off the network.
//
//   RECEPT_LIVE_HANDLER=<repo>/plugins/agent_receptacle/handlers/market_mcp ./test_mcp "[handler-live]"
//
// The handler's .venv must exist (python -m venv .venv, then pip install -r
// requirements.txt).
TEST_CASE("live: a Python stdio handler from handlers.d answers tools/call",
          "[.][handler-live]")
{
    namespace fs = std::filesystem;
    const char *dir = std::getenv("RECEPT_LIVE_HANDLER");
    if (!dir || !*dir)
        SKIP("RECEPT_LIVE_HANDLER is not set");

    const fs::path root = test_support::unique_tmp_path("recept-live-");
    fs::create_directories(root / "handlers.d");
    const fs::path link = root / "handlers.d" / "market";
    REQUIRE(test_support::make_directory_link(fs::path(dir), link));

    recept::McpConfig mcp;
    mcp.enabled = true;
    mcp.call_timeout = std::chrono::seconds(120);
    mcp.max_result_bytes = 2 * 1024 * 1024;
    std::map<std::string, recept::HandlerOverride> overrides;
    std::string err;
    std::vector<std::string> warnings;
    const bool loaded = recept::merge_handlers_d(
        (root / "handlers.d").string(), mcp, overrides,
        {}, &err, &warnings);
    test_support::remove_directory_link(link); // the link only
    fs::remove_all(root);
    INFO(err);
    REQUIRE(loaded);
    REQUIRE(mcp.servers.size() == 1);
    INFO("command[0] = " << mcp.servers.front().command.front());
    mcp.default_server = mcp.servers.front().name;

    auto mgr = std::make_shared<recept::McpServerManager>(mcp);
    std::vector<std::string> start_warnings;
    const std::size_t up = mgr->start_all(&start_warnings);
    for (const auto &w : start_warnings)
        UNSCOPED_INFO(w);
    REQUIRE(up == 1);

    recept::McpCallHandler handler(mgr);
    const json req = {
        {"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"}, {"params", {{"name", "snapshot"}, {"arguments", {{"symbols", json::array({"BTC"})}, {"interval", "1h"}, {"lookback_hours", 24}}}}}};
    const auto result =
        handler.handle(make_envelope("mcp.call", req.dump()), {});
    const std::string body = payload_str(result);
    INFO(body.substr(0, 600));
    REQUIRE_FALSE(result.is_error);
    const json response = json::parse(body);
    REQUIRE(response["id"] == 7);
    REQUIRE(response["result"].is_object());
    REQUIRE_FALSE(response["result"].value("isError", false));
    mgr->shutdown_all();
}
