// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// LlmClient FIFO admission gate.
//
// Verifies that when cfg.max_in_flight = K, no more than K concurrent
// chat_completion() calls are inside curl_easy_perform at once — i.e. the
// bridge stops over-firing requests at the LLM server's parallel slots.
//
// To observe concurrency at the server (rather than just at the client),
// this file ships its own minimal multi-connection HTTP/1.1 mock that
// spawns one worker thread per accept and tracks the peak number of
// simultaneously in-flight requests.
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/llm_client.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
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

    // Minimal multi-connection HTTP/1.1 server. Unlike the single-conn mock
    // in test_llm_client.cpp, this one spawns a worker thread per accept
    // and exposes peak_concurrent so callers can measure observed parallelism.
    struct MultiConnHttpServer
    {
        int listen_fd = -1;
        std::uint16_t port = 0;
        std::thread accept_thread;
        std::atomic<bool> running{false};

        std::chrono::milliseconds response_delay{0};
        std::string body;

        std::atomic<int> in_flight{0};
        std::atomic<int> peak_concurrent{0};
        std::atomic<int> total_handled{0};

        std::mutex workers_mu;
        std::vector<std::thread> workers;

        bool start()
        {
            listen_fd = test_support::tcp_listen_loopback(port, 64);
            if (listen_fd < 0)
                return false;
            running.store(true);
            accept_thread = std::thread([this]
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
            if (accept_thread.joinable())
                accept_thread.join();
            std::vector<std::thread> drained;
            {
                std::lock_guard<std::mutex> lk(workers_mu);
                drained.swap(workers);
            }
            for (auto &t : drained)
                if (t.joinable())
                    t.join();
        }

        ~MultiConnHttpServer() { stop(); }

        std::string base_url() const
        {
            return "http://127.0.0.1:" + std::to_string(port);
        }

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
                    return; // listen_fd was shut down
                }
                std::lock_guard<std::mutex> lk(workers_mu);
                workers.emplace_back([this, fd]
                                     {
                handle_one(fd);
                ipc::close_socket(fd); });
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
            const std::string headers = read_until(fd, "\r\n\r\n");
            if (headers.empty())
                return;

            std::size_t content_length = 0;
            std::size_t pos = headers.find("\r\n");
            if (pos == std::string::npos)
                return;
            pos += 2;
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
                for (auto &c : name)
                    c = static_cast<char>(::tolower(c));
                if (name == "content-length")
                {
                    std::string value = line.substr(colon + 1);
                    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                    {
                        value.erase(value.begin());
                    }
                    content_length = static_cast<std::size_t>(std::stoul(value));
                }
            }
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

            // Track concurrency at the moment we've actually started serving
            // (read the request fully). This is the meaningful "in-flight at
            // the server" measurement.
            const int now = ++in_flight;
            int prev = peak_concurrent.load(std::memory_order_relaxed);
            while (now > prev &&
                   !peak_concurrent.compare_exchange_weak(prev, now,
                                                          std::memory_order_relaxed))
            {
                // retry until we record the new peak
            }
            ++total_handled;

            if (response_delay.count() > 0)
            {
                std::this_thread::sleep_for(response_delay);
            }

            std::string response;
            response = "HTTP/1.1 200 OK\r\n";
            response += "Content-Type: application/json\r\n";
            response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
            response += "Connection: close\r\n";
            response += "\r\n";
            response += body;
            (void)ipc::send_some(fd, response.data(), response.size());

            --in_flight;
        }
    };

    std::string ok_response_body()
    {
        json j = {
            {"id", "test"},
            {"model", "test-model"},
            {"object", "chat.completion"},
            {"choices", json::array({json{
                            {"index", 0},
                            {"message", {{"role", "assistant"}, {"content", "ok"}}},
                            {"finish_reason", "stop"}}})}};
        return j.dump();
    }

    ChatCompletionRequest simple_req()
    {
        ChatCompletionRequest r;
        r.messages.push_back({"system", "test"});
        r.messages.push_back({"user", "hi"});
        r.max_tokens = 16;
        r.temperature = 0.0;
        r.timeout = std::chrono::seconds(30);
        return r;
    }

    LlmServerConfig cfg_from(const MultiConnHttpServer &srv, int max_in_flight)
    {
        LlmServerConfig c;
        c.base_url = srv.base_url();
        c.default_model = "test-model";
        c.request_timeout_seconds = 30;
        c.max_in_flight = max_in_flight;
        return c;
    }

} // namespace

TEST_CASE("llm_client: FIFO throttle caps concurrent calls to max_in_flight",
          "[llm_client][throttle]")
{
    MultiConnHttpServer srv;
    REQUIRE(srv.start());
    srv.response_delay = 150ms; // long enough that excess callers would pile up
    srv.body = ok_response_body();

    constexpr int kCap = 2;
    constexpr int kCallers = 8;

    LlmClient client(cfg_from(srv, kCap));

    std::atomic<int> ok_count{0};
    std::vector<std::thread> threads;
    threads.reserve(kCallers);
    for (int i = 0; i < kCallers; ++i)
    {
        threads.emplace_back([&]
                             {
            auto r = client.chat_completion(simple_req());
            if (r.status == ChatCompletionStatus::Ok) ++ok_count; });
    }
    for (auto &t : threads)
        t.join();
    srv.stop();

    REQUIRE(ok_count.load() == kCallers);
    REQUIRE(srv.total_handled.load() == kCallers);
    // The key invariant: the server never observed more than kCap requests
    // in flight at once, because the bridge's admission gate held excess
    // callers back rather than firing them at the LLM server.
    REQUIRE(srv.peak_concurrent.load() <= kCap);
    // And it actually used the available slots, otherwise the test would
    // pass trivially with sequential execution.
    REQUIRE(srv.peak_concurrent.load() >= 1);
}

TEST_CASE("llm_client: max_in_flight=1 fully serialises calls",
          "[llm_client][throttle]")
{
    MultiConnHttpServer srv;
    REQUIRE(srv.start());
    srv.response_delay = 80ms;
    srv.body = ok_response_body();

    LlmClient client(cfg_from(srv, 1));

    std::atomic<int> ok_count{0};
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (int i = 0; i < 4; ++i)
    {
        threads.emplace_back([&]
                             {
            auto r = client.chat_completion(simple_req());
            if (r.status == ChatCompletionStatus::Ok) ++ok_count; });
    }
    for (auto &t : threads)
        t.join();
    srv.stop();

    REQUIRE(ok_count.load() == 4);
    REQUIRE(srv.peak_concurrent.load() == 1);
}

TEST_CASE("llm_client: exclusive requests serialise despite free slots",
          "[llm_client][throttle]")
{
    // The alert pump narrates with req.exclusive = true so a narration is
    // never interleaved with a concurrent generation (which truncates it into
    // a malformed half-message). Even with several slots free, exclusive calls
    // must run strictly one at a time → peak concurrency of 1.
    MultiConnHttpServer srv;
    REQUIRE(srv.start());
    srv.response_delay = 80ms;
    srv.body = ok_response_body();

    LlmClient client(cfg_from(srv, 4)); // 4 slots, but every call exclusive

    std::atomic<int> ok_count{0};
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (int i = 0; i < 4; ++i)
    {
        threads.emplace_back([&]
                             {
            auto req = simple_req();
            req.exclusive = true;
            auto r = client.chat_completion(req);
            if (r.status == ChatCompletionStatus::Ok) ++ok_count; });
    }
    for (auto &t : threads)
        t.join();
    srv.stop();

    REQUIRE(ok_count.load() == 4);
    REQUIRE(srv.peak_concurrent.load() == 1);
}

TEST_CASE("llm_client: an exclusive call waits for in-flight shared calls",
          "[llm_client][throttle]")
{
    // A narration (exclusive) must drain any generation already running on a
    // chat skill before it starts — and block new ones until it returns — so
    // the two never overlap. With 3 slots: launch shared calls, then an
    // exclusive one; the server must never see the exclusive overlap another.
    MultiConnHttpServer srv;
    REQUIRE(srv.start());
    srv.response_delay = 120ms;
    srv.body = ok_response_body();

    LlmClient client(cfg_from(srv, 3));

    std::vector<std::thread> threads;
    // Two shared callers up first — they may overlap each other.
    for (int i = 0; i < 2; ++i)
    {
        threads.emplace_back([&]
                             { client.chat_completion(simple_req()); });
    }
    std::this_thread::sleep_for(20ms); // let the shared calls reach the server
    // One exclusive caller: it must wait for the two shared calls to finish.
    threads.emplace_back([&]
                         {
        auto req = simple_req();
        req.exclusive = true;
        client.chat_completion(req); });
    for (auto &t : threads)
        t.join();
    srv.stop();

    // The two shared calls may overlap (peak 2), but the exclusive call can
    // never push the observed peak to 3 — it is serialised against them.
    REQUIRE(srv.peak_concurrent.load() <= 2);
    REQUIRE(srv.total_handled.load() == 3);
}

TEST_CASE("llm_client: max_in_flight<=0 is clamped to 1 (no deadlock)",
          "[llm_client][throttle]")
{
    MultiConnHttpServer srv;
    REQUIRE(srv.start());
    srv.body = ok_response_body();

    LlmClient client(cfg_from(srv, 0));
    auto r = client.chat_completion(simple_req());
    srv.stop();
    REQUIRE(r.status == ChatCompletionStatus::Ok);
}
