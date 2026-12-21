// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 9 — LlmClient tests.
//
// A tiny single-threaded HTTP/1.1 server runs in a background thread,
// binding to 127.0.0.1:<ephemeral>. It parses the request line + headers,
// reads Content-Length bytes of body, then emits a canned response. The
// server is deliberately not a full HTTP implementation — it's just
// enough to exercise libcurl POST round-trips against a known fixture.
//
// Coverage:
//   * 2xx happy path: request body has correct model + messages, response
//     content is parsed.
//   * finish_reason="length" → ChatCompletionStatus::Truncated.
//   * 503 → ServerUnreachable.
//   * 400 with {"error": {"message": "..."}} → HttpError + message
//     forwarded.
//   * Connection refused (no server listening) → ServerUnreachable.
//   * Malformed JSON body on 200 → MalformedResponse.
//   * Timeout: server holds the connection past the per-request timeout.
//   * api_key sets Authorization: Bearer header.
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/llm_client.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "test_support.h"

#include "agent/plugin_ipc.h"

using namespace std::chrono_literals;
using json = nlohmann::json;
using y_llm_bridge::ChatCompletionRequest;
using y_llm_bridge::ChatCompletionStatus;
using y_llm_bridge::ChatMessage;
using y_llm_bridge::LlmClient;
using y_llm_bridge::LlmServerConfig;

namespace ipc = agent::plugin::ipc;

namespace
{
    // Minimal HTTP/1.1 server. Accepts ONE connection at a time, parses
    // `POST /v1/chat/completions` (the only path the bridge uses), and
    // responds with whatever the test set via `respond_with`.
    struct MockHttpServer
    {
        int listen_fd = -1;
        std::uint16_t port = 0;
        std::thread thread;
        std::atomic<bool> running{false};
        std::atomic<int> requests_handled{0};

        // Fixture knobs — set BEFORE the test issues its call.
        int status_code = 200;
        std::string status_reason = "OK";
        std::string content_type = "application/json";
        std::string body;
        // Optional delay before sending the response — used to test the
        // client's per-request timeout.
        std::chrono::milliseconds response_delay{0};

        // Captured copies of the last request seen. Populated under mu_.
        mutable std::mutex mu;
        std::optional<std::string> last_request_body;
        std::vector<std::pair<std::string, std::string>> last_request_headers;
        std::string last_request_path;

        bool start()
        {
            listen_fd = test_support::tcp_listen_loopback(port, 4);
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
            if (listen_fd >= 0)
            {
                ipc::shutdown_socket(listen_fd);
                ipc::close_socket(listen_fd);
                listen_fd = -1;
            }
            if (thread.joinable())
                thread.join();
        }

        std::string base_url() const
        {
            return "http://127.0.0.1:" + std::to_string(port);
        }

        ~MockHttpServer() { stop(); }

    private:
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
                handle_one(fd);
                ipc::close_socket(fd);
            }
        }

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
                {
                    return buf;
                }
            }
        }

        void handle_one(int fd)
        {
            // Read up to "\r\n\r\n" — the request headers.
            const std::string headers = read_until(fd, "\r\n\r\n");
            if (headers.empty())
                return;

            // Parse start line.
            const std::size_t first_eol = headers.find("\r\n");
            const std::string start_line = headers.substr(0, first_eol);
            std::string path;
            {
                const std::size_t s1 = start_line.find(' ');
                const std::size_t s2 = start_line.find(' ', s1 + 1);
                if (s1 != std::string::npos && s2 != std::string::npos)
                {
                    path = start_line.substr(s1 + 1, s2 - s1 - 1);
                }
            }

            std::size_t content_length = 0;
            std::vector<std::pair<std::string, std::string>> hdrs;
            {
                std::size_t pos = first_eol + 2;
                while (pos < headers.size() - 4)
                {
                    const std::size_t eol = headers.find("\r\n", pos);
                    if (eol == std::string::npos)
                        break;
                    const std::string line = headers.substr(pos, eol - pos);
                    pos = eol + 2;
                    const std::size_t colon = line.find(':');
                    if (colon == std::string::npos)
                        continue;
                    std::string name = line.substr(0, colon);
                    std::string value = line.substr(colon + 1);
                    // Trim leading space on value.
                    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                    {
                        value.erase(value.begin());
                    }
                    hdrs.emplace_back(name, value);
                    // Case-insensitive Content-Length match.
                    std::string lname;
                    lname.reserve(name.size());
                    for (char c : name)
                        lname.push_back(static_cast<char>(::tolower(c)));
                    if (lname == "content-length")
                    {
                        content_length = static_cast<std::size_t>(std::stoul(value));
                    }
                }
            }

            // Read body.
            std::string body_in;
            body_in.resize(content_length);
            std::size_t got = 0;
            while (got < content_length)
            {
                const auto n = ipc::read_some(fd, body_in.data() + got, content_length - got);
                if (n <= 0)
                    break;
                got += static_cast<std::size_t>(n);
            }

            {
                std::lock_guard<std::mutex> lk(mu);
                last_request_body = body_in;
                last_request_headers = hdrs;
                last_request_path = path;
            }
            requests_handled.fetch_add(1);

            if (response_delay.count() > 0)
            {
                std::this_thread::sleep_for(response_delay);
            }

            std::string response;
            response = "HTTP/1.1 " + std::to_string(status_code) + " " + status_reason + "\r\n";
            response += "Content-Type: " + content_type + "\r\n";
            response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
            response += "Connection: close\r\n";
            response += "\r\n";
            response += body;
            (void)ipc::send_some(fd, response.data(), response.size());
        }
    };

    LlmServerConfig cfg_from(const MockHttpServer &srv)
    {
        LlmServerConfig c;
        c.base_url = srv.base_url();
        c.default_model = "test-model";
        c.request_timeout_seconds = 5;
        return c;
    }

    ChatCompletionRequest simple_req(const std::string &user_text)
    {
        ChatCompletionRequest r;
        r.messages.push_back({"system", "test"});
        r.messages.push_back({"user", user_text});
        r.max_tokens = 16;
        r.temperature = 0.0;
        return r;
    }

    std::string ok_response(const std::string &content,
                            const std::string &finish_reason = "stop")
    {
        json j = {
            {"id", "test"},
            {"model", "test-model"},
            {"object", "chat.completion"},
            {"choices", json::array({json{
                            {"index", 0},
                            {"message", {{"role", "assistant"}, {"content", content}}},
                            {"finish_reason", finish_reason}}})}};
        return j.dump();
    }

} // namespace

TEST_CASE("llm_client: 2xx happy path returns model content", "[llm_client]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 200;
    srv.body = ok_response("Hi there!");

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::Ok);
    REQUIRE(res.content == "Hi there!");
    REQUIRE(res.finish_reason == "stop");
    REQUIRE(res.model_used == "test-model");
    REQUIRE(res.http_status == 200);

    REQUIRE(srv.last_request_path == "/v1/chat/completions");
    REQUIRE(srv.last_request_body.has_value());
    const auto body = json::parse(*srv.last_request_body);
    REQUIRE(body.contains("model"));
    REQUIRE(body["model"] == "test-model");
    REQUIRE(body.contains("stream"));
    REQUIRE(body["stream"] == false);
    REQUIRE(body["messages"].size() == 2);
    REQUIRE(body["messages"][1]["role"] == "user");
    REQUIRE(body["messages"][1]["content"] == "hello");
}

TEST_CASE("llm_client: usage block yields prompt + completion tokens",
          "[llm_client][usage]")
{
    // The bridge logs both halves on its generate_end/sample_end markers and
    // the dashboard splits them into the IN / OUT token tile, so BOTH have to
    // survive parsing. prompt_tokens is the whole prompt the model was fed —
    // not a server's own prompt-eval log count, which may cover only the uncached
    // part — which is why it is read from `usage` rather than inferred.
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 200;
    {
        json j = json::parse(ok_response("Hi there!"));
        j["usage"] = {{"prompt_tokens", 4732}, {"completion_tokens", 87}, {"total_tokens", 4819}};
        srv.body = j.dump();
    }

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::Ok);
    REQUIRE(res.prompt_tokens == 4732);
    REQUIRE(res.completion_tokens == 87);
}

TEST_CASE("llm_client: a response without usage leaves both counts at zero",
          "[llm_client][usage]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 200;
    srv.body = ok_response("Hi there!"); // no usage block (some proxies)

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::Ok);
    REQUIRE(res.prompt_tokens == 0);
    REQUIRE(res.completion_tokens == 0);
}

TEST_CASE("llm_client: finish_reason='length' surfaces as Truncated",
          "[llm_client][truncate]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 200;
    srv.body = ok_response("partial", "length");

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::Truncated);
    REQUIRE(res.content == "partial");
}

TEST_CASE("llm_client: 503 'loading model' -> ServerUnreachable", "[llm_client][error]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 503;
    srv.status_reason = "Service Unavailable";
    srv.body = R"({"error":{"message":"loading model"}})";

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::ServerUnreachable);
    REQUIRE(res.http_status == 503);
}

TEST_CASE("llm_client: 503 'no slot available' -> ServerBusy",
          "[llm_client][error][busy]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 503;
    srv.status_reason = "Service Unavailable";
    // A real server's payload (modulo schema drift between forks).
    srv.body = R"({"error":{"code":503,"message":"no slot available","type":"unavailable_error"}})";

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::ServerBusy);
    REQUIRE(res.http_status == 503);
    REQUIRE(res.error_message == "no slot available");
}

TEST_CASE("llm_client: 503 'task queue is full' -> ServerBusy",
          "[llm_client][error][busy]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 503;
    srv.status_reason = "Service Unavailable";
    srv.body = R"({"error":{"message":"task queue is full"}})";

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::ServerBusy);
}

TEST_CASE("llm_client: 503 'SLOTS ARE BUSY' (case-insensitive) -> ServerBusy",
          "[llm_client][error][busy]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 503;
    srv.status_reason = "Service Unavailable";
    srv.body = R"({"error":{"message":"SLOTS ARE BUSY"}})";

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::ServerBusy);
}

TEST_CASE("llm_client: 400 with OpenAI-shaped error forwards the message",
          "[llm_client][error]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 400;
    srv.status_reason = "Bad Request";
    srv.body = R"({"error":{"message":"context window exceeded"}})";

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();

    REQUIRE(res.status == ChatCompletionStatus::HttpError);
    REQUIRE(res.http_status == 400);
    REQUIRE(res.error_message == "context window exceeded");
}

TEST_CASE("llm_client: connection refused -> ServerUnreachable",
          "[llm_client][error]")
{
    // Bind + close to grab an ephemeral port that's now guaranteed not
    // to have a listener.
    const std::uint16_t dead_port = test_support::dead_tcp_port();

    LlmServerConfig c;
    c.base_url = "http://127.0.0.1:" + std::to_string(dead_port);
    c.default_model = "test-model";
    c.request_timeout_seconds = 5;
    LlmClient client(c);
    auto res = client.chat_completion(simple_req("hello"));
    REQUIRE(res.status == ChatCompletionStatus::ServerUnreachable);
}

TEST_CASE("llm_client: malformed JSON body on 200 -> MalformedResponse",
          "[llm_client][error]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 200;
    srv.body = "{not valid json at all}";

    LlmClient client(cfg_from(srv));
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();
    REQUIRE(res.status == ChatCompletionStatus::MalformedResponse);
}

TEST_CASE("llm_client: per-request timeout -> Timeout", "[llm_client][error]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 200;
    srv.body = ok_response("late");
    srv.response_delay = 1500ms;

    LlmServerConfig c = cfg_from(srv);
    LlmClient client(c);
    ChatCompletionRequest req = simple_req("hello");
    req.timeout = 1s; // shorter than server's 1.5s delay
    auto res = client.chat_completion(req);
    srv.stop();
    REQUIRE(res.status == ChatCompletionStatus::Timeout);
}

TEST_CASE("llm_client: api_key sets Authorization: Bearer", "[llm_client][auth]")
{
    MockHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 200;
    srv.body = ok_response("ok");

    LlmServerConfig c = cfg_from(srv);
    c.api_key = "sekret";
    LlmClient client(c);
    auto res = client.chat_completion(simple_req("hello"));
    srv.stop();
    REQUIRE(res.status == ChatCompletionStatus::Ok);

    bool found = false;
    for (const auto &[k, v] : srv.last_request_headers)
    {
        std::string lk;
        lk.reserve(k.size());
        for (char ch : k)
            lk.push_back(static_cast<char>(::tolower(ch)));
        if (lk == "authorization")
        {
            REQUIRE(v == "Bearer sekret");
            found = true;
            break;
        }
    }
    REQUIRE(found);
}
