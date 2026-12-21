// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Focused Streamable HTTP session tests for the receptacle MCP client.
#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/mcp_client.h"
#include "y_agent_receptacle/mcp_handler.h"
#include "y_agent_receptacle/reverse_channel.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent/plugin_ipc.h"
#include "test_support.h"

namespace recept = y_agent_receptacle;
namespace ipc = agent::plugin::ipc;
using json = nlohmann::json;

namespace
{

    struct HttpRequest
    {
        std::string method;
        std::map<std::string, std::string> headers;
        std::string body;
    };

    std::string lower(std::string value)
    {
        for (char &c : value)
        {
            c = static_cast<char>(
                std::tolower(static_cast<unsigned char>(c)));
        }
        return value;
    }

    std::string trim(std::string value)
    {
        const auto first = value.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
            return {};
        const auto last = value.find_last_not_of(" \t\r\n");
        return value.substr(first, last - first + 1);
    }

    void write_all(int fd, const std::string &value)
    {
        std::size_t offset = 0;
        while (offset < value.size())
        {
            const std::ptrdiff_t n =
                ipc::send_some(fd, value.data() + offset, value.size() - offset);
            if (n <= 0)
                return;
            offset += static_cast<std::size_t>(n);
        }
    }

    HttpRequest read_request(int fd)
    {
        std::string raw;
        char buffer[2048];
        std::size_t header_end = std::string::npos;
        std::size_t content_length = 0;
        for (;;)
        {
            const std::ptrdiff_t n = ipc::read_some(fd, buffer, sizeof(buffer));
            if (n <= 0)
                break;
            raw.append(buffer, static_cast<std::size_t>(n));
            header_end = raw.find("\r\n\r\n");
            if (header_end == std::string::npos)
                continue;

            const std::string headers = raw.substr(0, header_end);
            const std::string marker = "Content-Length:";
            const auto length_pos = headers.find(marker);
            if (length_pos != std::string::npos)
            {
                content_length = static_cast<std::size_t>(
                    std::stoul(headers.substr(length_pos + marker.size())));
            }
            if (raw.size() >= header_end + 4 + content_length)
                break;
        }

        HttpRequest request;
        const auto first_line_end = raw.find("\r\n");
        if (first_line_end == std::string::npos)
            return request;
        const std::string first_line = raw.substr(0, first_line_end);
        const auto method_end = first_line.find(' ');
        request.method = first_line.substr(0, method_end);

        std::size_t pos = first_line_end + 2;
        while (pos < header_end)
        {
            const auto eol = raw.find("\r\n", pos);
            const std::string line =
                raw.substr(pos, (eol == std::string::npos ? header_end : eol) - pos);
            const auto colon = line.find(':');
            if (colon != std::string::npos)
            {
                request.headers[lower(trim(line.substr(0, colon)))] =
                    trim(line.substr(colon + 1));
            }
            if (eol == std::string::npos || eol >= header_end)
                break;
            pos = eol + 2;
        }
        if (header_end != std::string::npos)
            request.body = raw.substr(header_end + 4, content_length);
        return request;
    }

    std::string status_text(int status)
    {
        switch (status)
        {
        case 200:
            return "200 OK";
        case 202:
            return "202 Accepted";
        case 400:
            return "400 Bad Request";
        case 404:
            return "404 Not Found";
        case 500:
            return "500 Internal Server Error";
        default:
            return std::to_string(status) + " Test";
        }
    }

    class StatefulHttpServer
    {
    public:
        StatefulHttpServer()
        {
            // 127.0.0.1, a port the system picks.
            listen_fd_ = test_support::tcp_listen_loopback(port_, 16);
            REQUIRE(listen_fd_ >= 0);
            acceptor_ = std::thread([this]
                                    { accept_loop(); });
        }

        ~StatefulHttpServer()
        {
            {
                std::lock_guard<std::mutex> lock(mu_);
                stopping_ = true;
            }
            cv_.notify_all();
            if (listen_fd_ >= 0)
            {
                ipc::shutdown_socket(listen_fd_);
                ipc::close_socket(listen_fd_);
                listen_fd_ = -1;
            }
            if (acceptor_.joinable())
                acceptor_.join();
            for (auto &handler : handlers_)
                if (handler.joinable())
                    handler.join();
        }

        std::string url() const
        {
            return "http://127.0.0.1:" + std::to_string(port_) + "/mcp";
        }

        void expire_session(std::size_t stale_barrier = 1)
        {
            std::lock_guard<std::mutex> lock(mu_);
            session_valid_ = false;
            stale_barrier_ = stale_barrier;
            stale_arrivals_ = 0;
        }

        void fail_next_call_with_generic_400()
        {
            std::lock_guard<std::mutex> lock(mu_);
            generic_400_once_ = true;
        }

        void set_initialized_status(int status)
        {
            std::lock_guard<std::mutex> lock(mu_);
            initialized_status_ = status;
        }

        void fail_initialize_with_jsonrpc_error()
        {
            std::lock_guard<std::mutex> lock(mu_);
            initialize_rpc_error_ = true;
        }

        int initialize_count() const
        {
            std::lock_guard<std::mutex> lock(mu_);
            return initialize_count_;
        }

        // Raw body of the most recent initialize POST — lets a test assert on
        // the client capabilities the receptacle advertised upstream.
        std::string last_initialize_body() const
        {
            std::lock_guard<std::mutex> lock(mu_);
            return last_initialize_body_;
        }

        int stale_count() const
        {
            std::lock_guard<std::mutex> lock(mu_);
            return stale_count_;
        }

        int delete_count() const
        {
            std::lock_guard<std::mutex> lock(mu_);
            return delete_count_;
        }

        bool all_session_requests_had_headers() const
        {
            std::lock_guard<std::mutex> lock(mu_);
            return headers_ok_;
        }

        std::vector<std::string> forwarded_ids() const
        {
            std::lock_guard<std::mutex> lock(mu_);
            return forwarded_ids_;
        }

        void queue_reverse_requests(std::size_t count)
        {
            std::lock_guard<std::mutex> lock(mu_);
            reverse_request_count_ = count;
            reverse_requests_sent_ = false;
            reverse_responses_.clear();
        }

        bool wait_for_reverse_responses(
            std::size_t count, std::chrono::milliseconds timeout)
        {
            std::unique_lock<std::mutex> lock(mu_);
            return cv_.wait_for(lock, timeout, [&]
                                { return reverse_responses_.size() >= count; });
        }

        std::vector<json> reverse_responses() const
        {
            std::lock_guard<std::mutex> lock(mu_);
            return reverse_responses_;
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
                std::lock_guard<std::mutex> lock(handlers_mu_);
                handlers_.emplace_back([this, fd]
                                       { handle(fd); });
            }
        }

        void handle(int fd)
        {
            const HttpRequest request = read_request(fd);
            int status = 200;
            std::string body;
            std::string extra_headers;
            std::string content_type = "application/json";

            json rpc = json::parse(request.body, nullptr, false);
            const std::string method =
                rpc.is_object() && rpc.contains("method") &&
                        rpc["method"].is_string()
                    ? rpc["method"].get<std::string>()
                    : std::string{};

            if (request.method == "DELETE")
            {
                std::lock_guard<std::mutex> lock(mu_);
                ++delete_count_;
                headers_ok_ = headers_ok_ && has_protocol_header(request) &&
                              has_any_session_header(request);
            }
            else if (request.method == "GET")
            {
                std::lock_guard<std::mutex> lock(mu_);
                const bool session_matches =
                    request.headers.contains("mcp-session-id") &&
                    request.headers.at("mcp-session-id") == current_session_;
                headers_ok_ = headers_ok_ && session_matches &&
                              has_protocol_header(request);
                if (!session_valid_ || !session_matches)
                {
                    status = 404;
                    body = R"({"error":"invalid session ID"})";
                }
                else
                {
                    content_type = "text/event-stream";
                    if (!reverse_requests_sent_)
                    {
                        for (std::size_t i = 0;
                             i < reverse_request_count_; ++i)
                        {
                            body += "data: " +
                                    json{{"jsonrpc", "2.0"},
                                         {"id", "reverse-" + std::to_string(i)},
                                         {"method", "sampling/createMessage"},
                                         {"params", json::object()}}
                                        .dump() +
                                    "\n\n";
                        }
                        reverse_requests_sent_ = true;
                    }
                }
            }
            else if (method == "initialize")
            {
                std::lock_guard<std::mutex> lock(mu_);
                ++initialize_count_;
                last_initialize_body_ = request.body;
                current_session_ =
                    "stateful-session-" + std::to_string(initialize_count_);
                session_valid_ = true;
                extra_headers = "mCp-SeSsIoN-iD: " + current_session_ + "\r\n";
                if (initialize_rpc_error_)
                {
                    body = json{{"jsonrpc", "2.0"},
                                {"id", rpc.value("id", json(nullptr))},
                                {"error",
                                 {{"code", -32602},
                                  {"message", "unsupported initialize"}}}}
                               .dump();
                }
                else
                {
                    body = json{{"jsonrpc", "2.0"},
                                {"id", rpc.value("id", json(nullptr))},
                                {"result",
                                 {{"protocolVersion", protocol_version_},
                                  {"capabilities", json::object()},
                                  {"serverInfo",
                                   {{"name", "stateful-http"},
                                    {"version", "1"}}}}}}
                               .dump();
                }
            }
            else if (rpc.is_object() && !rpc.contains("method") &&
                     rpc.contains("id"))
            {
                std::lock_guard<std::mutex> lock(mu_);
                const bool session_matches =
                    request.headers.contains("mcp-session-id") &&
                    request.headers.at("mcp-session-id") == current_session_;
                headers_ok_ = headers_ok_ && session_matches &&
                              has_protocol_header(request);
                if (!session_valid_ || !session_matches)
                {
                    status = 404;
                    body = R"({"error":"invalid session ID"})";
                }
                else
                {
                    status = 202;
                    reverse_responses_.push_back(rpc);
                    cv_.notify_all();
                }
            }
            else
            {
                bool stale = false;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    const bool session_matches =
                        request.headers.contains("mcp-session-id") &&
                        request.headers.at("mcp-session-id") == current_session_;
                    headers_ok_ = headers_ok_ && session_matches &&
                                  has_protocol_header(request);

                    if (generic_400_once_ &&
                        method != "notifications/initialized" &&
                        rpc.value("id", json(nullptr)) != "recept-tools")
                    {
                        generic_400_once_ = false;
                        status = 400;
                        body = R"({"error":"ordinary bad request"})";
                    }
                    else if (!session_valid_ || !session_matches)
                    {
                        stale = true;
                        ++stale_count_;
                        ++stale_arrivals_;
                        cv_.notify_all();
                        cv_.wait(lock, [this]
                                 { return stopping_ ||
                                          stale_arrivals_ >= stale_barrier_; });
                    }
                    else if (method == "notifications/initialized")
                    {
                        status = initialized_status_;
                    }
                    else if (rpc.value("id", json(nullptr)) == "recept-tools")
                    {
                        body = json{{"jsonrpc", "2.0"},
                                    {"id", "recept-tools"},
                                    {"result",
                                     {{"tools",
                                       json::array(
                                           {{{"name", "echo"},
                                             {"description", "Echo input"},
                                             {"inputSchema",
                                              {{"type", "object"}}}}})}}}}
                                   .dump();
                    }
                    else
                    {
                        forwarded_ids_.push_back(rpc["id"].dump());
                        body = json{{"jsonrpc", "2.0"},
                                    {"id", rpc.value("id", json(nullptr))},
                                    {"result",
                                     {{"session", current_session_}}}}
                                   .dump();
                    }
                }
                if (stale)
                {
                    status = 404;
                    body = R"({"error":"invalid session ID"})";
                }
            }

            const std::string response =
                "HTTP/1.1 " + status_text(status) + "\r\n" +
                "Content-Type: " + content_type + "\r\n" + extra_headers +
                "Content-Length: " + std::to_string(body.size()) + "\r\n" +
                "Connection: close\r\n\r\n" + body;
            write_all(fd, response);
            ipc::close_socket(fd);
        }

        bool has_protocol_header(const HttpRequest &request) const
        {
            const auto it = request.headers.find("mcp-protocol-version");
            return it != request.headers.end() &&
                   it->second == protocol_version_;
        }

        static bool has_any_session_header(const HttpRequest &request)
        {
            const auto it = request.headers.find("mcp-session-id");
            return it != request.headers.end() && !it->second.empty();
        }

        int listen_fd_ = -1;
        std::uint16_t port_ = 0;
        std::thread acceptor_;
        mutable std::mutex handlers_mu_;
        std::vector<std::thread> handlers_;

        mutable std::mutex mu_;
        std::condition_variable cv_;
        bool stopping_ = false;
        bool session_valid_ = false;
        bool generic_400_once_ = false;
        bool initialize_rpc_error_ = false;
        bool headers_ok_ = true;
        int initialized_status_ = 202;
        int initialize_count_ = 0;
        int stale_count_ = 0;
        int delete_count_ = 0;
        std::size_t stale_barrier_ = 1;
        std::size_t stale_arrivals_ = 0;
        std::size_t reverse_request_count_ = 0;
        bool reverse_requests_sent_ = false;
        std::vector<json> reverse_responses_;
        std::vector<std::string> forwarded_ids_;
        std::string current_session_;
        std::string last_initialize_body_;
        const std::string protocol_version_ = "2025-03-26";
    };

    std::unique_ptr<recept::McpClient> make_client(
        const StatefulHttpServer &server)
    {
        recept::McpServerConfig config;
        config.name = "stateful";
        config.transport = "http";
        config.url = server.url();
        return recept::make_mcp_client(config);
    }

    json request(const std::string &id)
    {
        return {{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/list"}};
    }

    recept::McpServerConfig server_config(const StatefulHttpServer &server)
    {
        recept::McpServerConfig config;
        config.name = "stateful";
        config.transport = "http";
        config.url = server.url();
        return config;
    }

    recept::McpConfig manager_config(const StatefulHttpServer &server)
    {
        recept::McpConfig config;
        config.enabled = true;
        config.servers = {server_config(server)};
        config.default_server = "stateful";
        config.call_timeout = std::chrono::seconds(10);
        return config;
    }

    recept::Envelope make_envelope(const std::string &capability,
                                   const std::string &payload_text)
    {
        recept::Envelope envelope;
        envelope.protocol = std::string(recept::kProtocol);
        envelope.message_id = "m1";
        envelope.capability = capability;
        envelope.content_type = std::string(recept::kContentTypeJson);
        envelope.payload.assign(payload_text.begin(), payload_text.end());
        return envelope;
    }

    std::string payload_str(const recept::CapabilityResult &result)
    {
        return std::string(result.payload.begin(), result.payload.end());
    }

} // namespace

TEST_CASE("stateful HTTP echoes session headers and deletes on shutdown",
          "[mcp][http][session]")
{
    StatefulHttpServer server;
    auto client = make_client(server);
    REQUIRE(client);

    std::string error;
    REQUIRE(client->start(&error));
    REQUIRE(client->tools().size() == 1);

    const auto response =
        client->call_raw(request("one").dump(), std::chrono::seconds(5),
                         nullptr, 1024 * 1024);
    REQUIRE(response.ok());
    REQUIRE(json::parse(response.raw_json)["result"]["session"] ==
            "stateful-session-1");
    client->shutdown();

    REQUIRE(server.initialize_count() == 1);
    REQUIRE(server.delete_count() == 1);
    REQUIRE(server.all_session_requests_had_headers());
}

TEST_CASE("shared upstream sessions namespace duplicate caller ids",
          "[mcp][http][session][concurrency]")
{
    StatefulHttpServer server;
    auto client = make_client(server);
    REQUIRE(client->start());

    recept::McpResponse first;
    recept::McpResponse second;
    std::thread a([&]
                  { first = client->call_raw(request("3").dump(),
                                             std::chrono::seconds(5), nullptr,
                                             1024 * 1024); });
    std::thread b([&]
                  { second = client->call_raw(request("3").dump(),
                                              std::chrono::seconds(5), nullptr,
                                              1024 * 1024); });
    a.join();
    b.join();

    REQUIRE(first.ok());
    REQUIRE(second.ok());
    REQUIRE(json::parse(first.raw_json)["id"] == "3");
    REQUIRE(json::parse(second.raw_json)["id"] == "3");
    const auto upstream_ids = server.forwarded_ids();
    REQUIRE(upstream_ids.size() == 2);
    REQUIRE(upstream_ids[0] != upstream_ids[1]);
    REQUIRE(upstream_ids[0] != R"("3")");
    REQUIRE(upstream_ids[1] != R"("3")");
    client->shutdown();
}

TEST_CASE("stateful HTTP refreshes one stale session and retries once",
          "[mcp][http][session]")
{
    StatefulHttpServer server;
    auto client = make_client(server);
    REQUIRE(client->start());
    server.expire_session();

    const auto response =
        client->call_raw(request("retry").dump(), std::chrono::seconds(5),
                         nullptr, 1024 * 1024);
    REQUIRE(response.ok());
    REQUIRE(json::parse(response.raw_json)["result"]["session"] ==
            "stateful-session-2");
    REQUIRE(server.initialize_count() == 2);
    REQUIRE(server.stale_count() == 1);
    client->shutdown();
}

TEST_CASE("concurrent stale callers share one replacement HTTP session",
          "[mcp][http][session][concurrency]")
{
    StatefulHttpServer server;
    auto client = make_client(server);
    REQUIRE(client->start());
    server.expire_session(2);

    recept::McpResponse first;
    recept::McpResponse second;
    std::thread a([&]
                  { first = client->call_raw(request("a").dump(),
                                             std::chrono::seconds(10), nullptr,
                                             1024 * 1024); });
    std::thread b([&]
                  { second = client->call_raw(request("b").dump(),
                                              std::chrono::seconds(10), nullptr,
                                              1024 * 1024); });
    a.join();
    b.join();

    REQUIRE(first.ok());
    REQUIRE(second.ok());
    REQUIRE(server.stale_count() == 2);
    REQUIRE(server.initialize_count() == 2);
    REQUIRE(json::parse(first.raw_json)["result"]["session"] ==
            "stateful-session-2");
    REQUIRE(json::parse(second.raw_json)["result"]["session"] ==
            "stateful-session-2");
    client->shutdown();
}

TEST_CASE("ordinary HTTP 400 does not trigger a session handshake",
          "[mcp][http][session]")
{
    StatefulHttpServer server;
    auto client = make_client(server);
    REQUIRE(client->start());
    server.fail_next_call_with_generic_400();

    const auto response =
        client->call_raw(request("bad").dump(), std::chrono::seconds(5),
                         nullptr, 1024 * 1024);
    REQUIRE(response.status == recept::McpStatus::TransportErr);
    REQUIRE(server.initialize_count() == 1);
    client->shutdown();
}

TEST_CASE("initialized notification requires a successful HTTP status",
          "[mcp][http][session]")
{
    StatefulHttpServer server;
    server.set_initialized_status(500);
    auto client = make_client(server);

    std::string error;
    REQUIRE_FALSE(client->start(&error));
    REQUIRE(error.find("initialized notification failed") !=
            std::string::npos);
    REQUIRE(error.find("500") != std::string::npos);
    REQUIRE(server.initialize_count() == 1);
}

TEST_CASE("initialize JSON-RPC errors do not start the MCP client",
          "[mcp][http][session][handshake]")
{
    StatefulHttpServer server;
    server.fail_initialize_with_jsonrpc_error();
    auto client = make_client(server);

    std::string error;
    REQUIRE_FALSE(client->start(&error));
    REQUIRE_FALSE(client->started());
    REQUIRE(error.find("initialize returned no result") !=
            std::string::npos);
    REQUIRE(server.initialize_count() == 1);
}

// The receptacle owns exactly one upstream MCP session per server. Answering
// the peer's initialize locally is what keeps that true: forwarding it would
// mint a second session whose response headers we discard, leaking one per
// bridge re-handshake.
TEST_CASE("mcp.call initialize does not mint a second HTTP session",
          "[mcp][http][session][handshake]")
{
    StatefulHttpServer server;
    auto manager =
        std::make_shared<recept::McpServerManager>(manager_config(server));
    REQUIRE(manager->start_all() >= 1);
    REQUIRE(server.initialize_count() == 1);

    recept::McpCallHandler handler(manager);
    const json req = {
        {"jsonrpc", "2.0"},
        {"id", "peer-init"},
        {"method", "initialize"},
        {"params",
         {{"protocolVersion", "2024-11-05"},
          {"capabilities", json::object()},
          {"clientInfo", {{"name", "bridge"}, {"version", "1"}}}}},
    };
    const auto result =
        handler.handle(make_envelope("mcp.call", req.dump()), {});

    REQUIRE_FALSE(result.is_error);
    const json response = json::parse(payload_str(result));
    REQUIRE(response["id"] == "peer-init");
    REQUIRE(response["result"]["serverInfo"]["name"] == "stateful-http");
    REQUIRE(response["result"]["protocolVersion"] == "2025-03-26");
    // The peer handshake was answered from cache — no second upstream session.
    REQUIRE(server.initialize_count() == 1);
    manager->shutdown_all();
}

// sampling is an MCP *client* capability, so it belongs only in the
// receptacle's own initialize request to the upstream server, and only when
// a reverse channel is configured to service it.
TEST_CASE("mcp HTTP initialize advertises sampling when reverse_channel is on",
          "[mcp][http][reverse]")
{
    StatefulHttpServer server;
    auto config = server_config(server);
    config.reverse_channel.enabled = true;
    config.reverse_channel.peer_session_id =
        "00112233445566778899aabbccddeeff";
    auto client = recept::make_mcp_client(config);
    REQUIRE(client);

    std::string error;
    REQUIRE(client->start(&error));
    const json init =
        json::parse(server.last_initialize_body(), nullptr, false);
    REQUIRE(init.is_object());
    REQUIRE(init["params"]["capabilities"].contains("sampling"));
    client->shutdown();
}

TEST_CASE("mcp HTTP initialize omits sampling when reverse_channel is off",
          "[mcp][http][reverse]")
{
    StatefulHttpServer server;
    auto client = recept::make_mcp_client(server_config(server));
    REQUIRE(client);

    std::string error;
    REQUIRE(client->start(&error));
    const json init =
        json::parse(server.last_initialize_body(), nullptr, false);
    REQUIRE(init.is_object());
    REQUIRE_FALSE(init["params"]["capabilities"].contains("sampling"));
    client->shutdown();
}

TEST_CASE("mcp HTTP reverse listener dispatches four requests concurrently",
          "[mcp][http][reverse][concurrency]")
{
    StatefulHttpServer server;
    server.queue_reverse_requests(4);
    auto hub = std::make_shared<recept::ReverseChannelHub>();

    std::mutex barrier_mu;
    std::condition_variable barrier_cv;
    int arrivals = 0;
    bool transport_ok = true;
    hub->set_transport(
        [&](const std::string &session_id, const std::string &wire,
            const std::string &message_id, std::chrono::milliseconds,
            std::string *error)
        {
            const auto outbound = recept::decode(wire);
            if (!outbound)
            {
                if (error)
                    *error = "invalid outbound envelope";
                std::lock_guard<std::mutex> lock(barrier_mu);
                transport_ok = false;
                return false;
            }
            const json wrapped = json::parse(std::string(
                outbound->payload.begin(), outbound->payload.end()));
            {
                std::unique_lock<std::mutex> lock(barrier_mu);
                ++arrivals;
                barrier_cv.notify_all();
                if (!barrier_cv.wait_for(
                        lock, std::chrono::seconds(5),
                        [&]
                        { return arrivals == 4; }))
                {
                    transport_ok = false;
                    if (error)
                        *error = "reverse requests were serialized";
                    return false;
                }
            }

            const std::string response =
                json{{"jsonrpc", "2.0"},
                     {"id", wrapped["request"]["id"]},
                     {"result", {{"ok", true}}}}
                    .dump();
            recept::Envelope reply;
            reply.message_id = "reply-" + message_id;
            reply.reply_to = message_id;
            reply.capability = "mcp.server_request";
            reply.payload.assign(response.begin(), response.end());
            const bool handled = hub->handle_reply(
                session_id, recept::encode_json(reply));
            if (!handled)
            {
                std::lock_guard<std::mutex> lock(barrier_mu);
                transport_ok = false;
            }
            return handled;
        });

    auto config = server_config(server);
    config.reverse_channel.enabled = true;
    config.reverse_channel.peer_session_id =
        "00112233445566778899aabbccddeeff";
    config.reverse_channel.timeout = std::chrono::seconds(10);
    auto client = recept::make_mcp_client(config, hub);
    REQUIRE(client);
    std::string error;
    REQUIRE(client->start(&error));

    REQUIRE(server.wait_for_reverse_responses(
        4, std::chrono::seconds(5)));
    client->shutdown();
    {
        std::lock_guard<std::mutex> lock(barrier_mu);
        REQUIRE(transport_ok);
        REQUIRE(arrivals == 4);
    }
    auto responses = server.reverse_responses();
    REQUIRE(responses.size() == 4);
    for (const auto &response : responses)
        REQUIRE(response["result"]["ok"] == true);
}

TEST_CASE("mcp HTTP stale recovery cancels a parked reverse request",
          "[mcp][http][reverse][stale]")
{
    StatefulHttpServer server;
    server.queue_reverse_requests(1);
    auto hub = std::make_shared<recept::ReverseChannelHub>();

    std::mutex sent_mu;
    std::condition_variable sent_cv;
    bool sent = false;
    hub->set_transport(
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

    auto config = server_config(server);
    config.reverse_channel.enabled = true;
    config.reverse_channel.peer_session_id =
        "00112233445566778899aabbccddeeff";
    config.reverse_channel.timeout = std::chrono::seconds(60);
    auto client = recept::make_mcp_client(config, hub);
    REQUIRE(client);
    std::string error;
    REQUIRE(client->start(&error));
    {
        std::unique_lock<std::mutex> lock(sent_mu);
        REQUIRE(sent_cv.wait_for(lock, std::chrono::seconds(5),
                                 [&]
                                 { return sent; }));
    }

    server.expire_session();
    const auto started = std::chrono::steady_clock::now();
    const auto response = client->call_raw(
        request("refresh").dump(), std::chrono::seconds(5), {}, 4096);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE(response.ok());
    REQUIRE(elapsed < std::chrono::seconds(5));
    REQUIRE(server.initialize_count() == 2);
    client->shutdown();
}
