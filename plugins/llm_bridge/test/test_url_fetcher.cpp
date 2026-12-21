// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 10 — UrlFetcher tests.
//
// The interesting code paths:
//   * Static helpers (looks_like_http_url, is_blocked_ip, html_to_text)
//     are pure functions and tested directly.
//   * Live fetches use a tiny HTTP fixture bound to 127.0.0.1. The SSRF
//     guard would reject that by default, so the fixture flips
//     `allow_private_hosts=true` to whitelist loopback.
//   * Body-cap is exercised by sending a response larger than
//     `max_body_bytes` and asserting FetchStatus::BodyTooLarge.
//   * A separate fixture with a non-loopback IP literal in the URL
//     (e.g. 10.0.0.1) is rejected even when the host resolves
//     successfully — that's the SSRF guard's job.
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/url_fetcher.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "test_support.h"

#include "agent/plugin_ipc.h"
#include "agent/plugin_util.h"

using y_llm_bridge::FetchResult;
using y_llm_bridge::FetchStatus;
using y_llm_bridge::UrlFetcher;

namespace ipc = agent::plugin::ipc;
namespace util = agent::plugin::util;

namespace
{
    // Tiny single-connection-at-a-time HTTP/1.1 fixture, distilled from
    // test_llm_client.cpp's MockHttpServer. We don't reuse that struct
    // directly because it expects POST bodies; this one handles GET.
    struct TinyHttpServer
    {
        int listen_fd = -1;
        std::uint16_t port = 0;
        std::thread thread;
        std::atomic<bool> running{false};

        int status_code = 200;
        std::string status_reason = "OK";
        std::string content_type = "text/plain";
        std::string body = "hello world";
        std::string location; // sent as a Location header when set
        bool tunnel_proxy = false;
        std::string tunnel_request;
        std::chrono::milliseconds response_delay{0};
        std::atomic<int> requests{0};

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

        std::string url(const std::string &path = "/") const
        {
            return "http://127.0.0.1:" + std::to_string(port) + path;
        }

        ~TinyHttpServer() { stop(); }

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
                handle(fd);
                ipc::close_socket(fd);
            }
        }

        static std::string read_headers(int fd)
        {
            // Read until "\r\n\r\n".
            std::string buf;
            char c;
            while (true)
            {
                const auto n = ipc::read_some(fd, &c, 1);
                if (n <= 0)
                    return {};
                buf.push_back(c);
                if (buf.size() >= 4 &&
                    buf.compare(buf.size() - 4, 4, "\r\n\r\n") == 0)
                    break;
            }
            return buf;
        }

        void handle(int fd)
        {
            std::string headers = read_headers(fd);
            if (tunnel_proxy)
            {
                tunnel_request = headers.substr(0, headers.find("\r\n"));
                if (!tunnel_request.starts_with("CONNECT "))
                    return;
                const std::string established = "HTTP/1.1 200 Connection Established\r\n\r\n";
                (void)ipc::send_some(fd, established.data(), established.size());
                headers = read_headers(fd);
            }
            if (headers.empty())
                return;
            requests.fetch_add(1);
            if (response_delay.count() > 0)
                std::this_thread::sleep_for(response_delay);
            std::string resp;
            resp = "HTTP/1.1 " + std::to_string(status_code) + " " + status_reason + "\r\n";
            resp += "Content-Type: " + content_type + "\r\n";
            if (!location.empty())
                resp += "Location: " + location + "\r\n";
            resp += "Content-Length: " + std::to_string(body.size()) + "\r\n";
            resp += "Connection: close\r\n\r\n";
            resp += body;
            (void)ipc::send_some(fd, resp.data(), resp.size());
        }
    };

    // The proxy variables curl reads, set for one test and restored after.
    struct ProxyEnv
    {
        static constexpr const char *kNames[] = {"http_proxy", "https_proxy", "HTTPS_PROXY", "all_proxy",
                                                 "ALL_PROXY",  "no_proxy",    "NO_PROXY"};
        std::vector<std::pair<std::string, std::string>> saved; // name, value (set ones only)

        explicit ProxyEnv(const std::string &http_proxy)
        {
            for (const char *n : kNames)
            {
                if (const char *v = std::getenv(n))
                    saved.emplace_back(n, v);
                util::unset_env(n);
            }
            util::set_env("http_proxy", http_proxy);
        }
        ~ProxyEnv()
        {
            for (const char *n : kNames)
                util::unset_env(n);
            for (const auto &[n, v] : saved)
                util::set_env(n, v);
        }
    };

    UrlFetcher::Config base_cfg()
    {
        UrlFetcher::Config c;
        c.timeout_seconds = 5;
        c.max_body_bytes = 64 * 1024;
        c.max_redirects = 3;
        c.allow_private_hosts = true; // tests bind to 127.0.0.1
        c.user_agent = "y-llm-bridge-test";
        return c;
    }

} // namespace

TEST_CASE("url_fetcher: looks_like_http_url", "[url_fetcher]")
{
    REQUIRE(UrlFetcher::looks_like_http_url("http://example.com/x"));
    REQUIRE(UrlFetcher::looks_like_http_url("https://example.com/"));
    REQUIRE(UrlFetcher::looks_like_http_url("HTTP://EXAMPLE.COM/y"));
    REQUIRE_FALSE(UrlFetcher::looks_like_http_url(""));
    REQUIRE_FALSE(UrlFetcher::looks_like_http_url("example.com"));
    REQUIRE_FALSE(UrlFetcher::looks_like_http_url("ftp://example.com/"));
    REQUIRE_FALSE(UrlFetcher::looks_like_http_url("http:///no-host"));
    REQUIRE_FALSE(UrlFetcher::looks_like_http_url("http://example.com /x"));
}

TEST_CASE("url_fetcher: is_blocked_ip - IPv4 private + loopback ranges", "[url_fetcher]")
{
    REQUIRE(UrlFetcher::is_blocked_ip("127.0.0.1"));
    REQUIRE(UrlFetcher::is_blocked_ip("127.42.42.42"));
    REQUIRE(UrlFetcher::is_blocked_ip("10.0.0.1"));
    REQUIRE(UrlFetcher::is_blocked_ip("172.16.0.1"));
    REQUIRE(UrlFetcher::is_blocked_ip("172.31.255.255"));
    REQUIRE(UrlFetcher::is_blocked_ip("192.168.1.1"));
    REQUIRE(UrlFetcher::is_blocked_ip("169.254.169.254")); // AWS metadata
    REQUIRE(UrlFetcher::is_blocked_ip("0.0.0.0"));
    REQUIRE(UrlFetcher::is_blocked_ip("224.0.0.1"));
    REQUIRE(UrlFetcher::is_blocked_ip("255.255.255.255"));
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("8.8.8.8"));
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("1.1.1.1"));
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("172.15.0.1")); // just outside 172.16/12
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("172.32.0.1"));
    REQUIRE(UrlFetcher::is_blocked_ip("100.64.0.1"));      // CGNAT / tailnet
    REQUIRE(UrlFetcher::is_blocked_ip("100.127.255.254"));
    REQUIRE(UrlFetcher::is_blocked_ip("198.18.0.1"));      // benchmarking
    REQUIRE(UrlFetcher::is_blocked_ip("198.19.255.255"));
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("100.63.255.255")); // around 100.64/10
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("100.128.0.1"));
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("198.17.0.1"));     // around 198.18/15
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("198.20.0.1"));
}

TEST_CASE("url_fetcher: is_blocked_ip - IPv6 ranges and v4-mapped", "[url_fetcher]")
{
    REQUIRE(UrlFetcher::is_blocked_ip("::1"));
    REQUIRE(UrlFetcher::is_blocked_ip("::"));
    REQUIRE(UrlFetcher::is_blocked_ip("fc00::1")); // ULA
    REQUIRE(UrlFetcher::is_blocked_ip("fd12:3456::1"));
    REQUIRE(UrlFetcher::is_blocked_ip("fe80::1"));          // link-local
    REQUIRE(UrlFetcher::is_blocked_ip("ff02::1"));          // multicast
    REQUIRE(UrlFetcher::is_blocked_ip("::ffff:127.0.0.1")); // v4-mapped loopback
    REQUIRE(UrlFetcher::is_blocked_ip("::ffff:10.0.0.1"));
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("2606:4700:4700::1111")); // Cloudflare
    REQUIRE_FALSE(UrlFetcher::is_blocked_ip("::ffff:8.8.8.8"));       // v4-mapped public
}

TEST_CASE("url_fetcher: is_blocked_ip - non-IP literals are blocked conservatively",
          "[url_fetcher]")
{
    REQUIRE(UrlFetcher::is_blocked_ip("not-an-ip"));
    REQUIRE(UrlFetcher::is_blocked_ip(""));
}

TEST_CASE("url_fetcher: html_to_text strips tags and collapses whitespace",
          "[url_fetcher]")
{
    const std::string html =
        "<html><head><title>T</title>"
        "<script>alert('x');</script>"
        "<style>body{color:red}</style></head>"
        "<body><p>Hello  &amp;  <b>world</b>.</p>"
        "<p>Second &lt;line&gt;.</p></body></html>";
    const std::string txt = UrlFetcher::html_to_text(html, 8 * 1024);
    REQUIRE(txt.find("alert") == std::string::npos);
    REQUIRE(txt.find("color:red") == std::string::npos);
    REQUIRE(txt.find("Hello & world.") != std::string::npos);
    REQUIRE(txt.find("Second <line>.") != std::string::npos);
}

TEST_CASE("url_fetcher: html_to_text caps at max_bytes", "[url_fetcher]")
{
    std::string html;
    for (int i = 0; i < 1000; ++i)
        html += "<p>abcdef</p>";
    const std::string txt = UrlFetcher::html_to_text(html, 200);
    REQUIRE(txt.size() <= 200 + 16); // allow [truncated] suffix
    REQUIRE(txt.find("[truncated]") != std::string::npos);
}

TEST_CASE("url_fetcher: fetch happy path against loopback fixture", "[url_fetcher]")
{
    TinyHttpServer srv;
    REQUIRE(srv.start());
    srv.body = "the body bytes";
    srv.content_type = "text/plain; charset=utf-8";

    UrlFetcher fetcher(base_cfg());
    const FetchResult r = fetcher.fetch(srv.url("/x"));
    srv.stop();

    REQUIRE(r.status == FetchStatus::Ok);
    REQUIRE(r.http_status == 200);
    REQUIRE(r.body == "the body bytes");
    REQUIRE(r.content_type.find("text/plain") != std::string::npos);
}

TEST_CASE("url_fetcher: SSRF guard rejects loopback by default", "[url_fetcher]")
{
    TinyHttpServer srv;
    REQUIRE(srv.start());

    UrlFetcher::Config c = base_cfg();
    c.allow_private_hosts = false; // re-enable the guard
    UrlFetcher fetcher(c);
    const FetchResult r = fetcher.fetch(srv.url("/x"));
    srv.stop();

    REQUIRE(r.status == FetchStatus::Blocked);
    REQUIRE_FALSE(r.error_message.empty());
}

TEST_CASE("url_fetcher: SSRF guard refuses a name that resolves to loopback", "[url_fetcher]")
{
    TinyHttpServer srv;
    REQUIRE(srv.start());

    UrlFetcher::Config c = base_cfg();
    c.allow_private_hosts = false;
    UrlFetcher fetcher(c);
    const FetchResult r = fetcher.fetch("http://localhost:" + std::to_string(srv.port) + "/x");
    srv.stop();

    REQUIRE(r.status == FetchStatus::Blocked);
    REQUIRE(srv.requests.load() == 0);
}

// The proxy is the loopback fixture (a proxy on the local network must be
// reachable); the targets are TEST-NET-3 literals nobody routes to, so only
// the proxy can answer.
TEST_CASE("url_fetcher: a configured proxy is used for a public target", "[url_fetcher]")
{
    TinyHttpServer proxy;
    proxy.tunnel_proxy = true;
    proxy.body = "via proxy";
    REQUIRE(proxy.start());
    ProxyEnv env("http://127.0.0.1:" + std::to_string(proxy.port));

    UrlFetcher::Config c = base_cfg();
    c.allow_private_hosts = false;
    UrlFetcher fetcher(c);
    const FetchResult r = fetcher.fetch("http://203.0.113.7/page");
    proxy.stop();

    REQUIRE(r.status == FetchStatus::Ok);
    REQUIRE(r.body == "via proxy");
    REQUIRE(proxy.requests.load() == 1);
    REQUIRE(proxy.tunnel_request == "CONNECT 203.0.113.7:80 HTTP/1.1");
}

TEST_CASE("url_fetcher: a private target is refused even through a proxy", "[url_fetcher]")
{
    TinyHttpServer proxy;
    REQUIRE(proxy.start());
    ProxyEnv env("http://127.0.0.1:" + std::to_string(proxy.port));

    UrlFetcher::Config c = base_cfg();
    c.allow_private_hosts = false;
    UrlFetcher fetcher(c);
    const FetchResult ip = fetcher.fetch("http://10.0.0.1/secret");
    const FetchResult name = fetcher.fetch("http://localhost/secret");
    proxy.stop();

    REQUIRE(ip.status == FetchStatus::Blocked);
    REQUIRE(name.status == FetchStatus::Blocked);
    REQUIRE(proxy.requests.load() == 0);
}

TEST_CASE("url_fetcher: every redirect hop is checked through a proxy", "[url_fetcher]")
{
    TinyHttpServer proxy;
    proxy.tunnel_proxy = true;
    proxy.status_code = 302;
    proxy.status_reason = "Found";
    proxy.location = "http://169.254.169.254/latest/meta-data/";
    REQUIRE(proxy.start());
    ProxyEnv env("http://127.0.0.1:" + std::to_string(proxy.port));

    UrlFetcher::Config c = base_cfg();
    c.allow_private_hosts = false;
    UrlFetcher fetcher(c);
    const FetchResult r = fetcher.fetch("http://203.0.113.7/start");
    proxy.stop();

    REQUIRE(r.status == FetchStatus::Blocked);
    REQUIRE(proxy.requests.load() == 1); // the first hop only
    REQUIRE(r.final_url == "http://169.254.169.254/latest/meta-data/");
}

TEST_CASE("url_fetcher: redirects are followed up to max_redirects", "[url_fetcher]")
{
    TinyHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 302;
    srv.status_reason = "Found";
    srv.location = srv.url("/again");

    UrlFetcher::Config c = base_cfg();
    c.max_redirects = 2;
    UrlFetcher fetcher(c);
    const FetchResult r = fetcher.fetch(srv.url("/x"));
    srv.stop();

    REQUIRE(r.status == FetchStatus::TooManyRedirects);
    REQUIRE(srv.requests.load() == 3); // the first request + 2 redirects
}

TEST_CASE("url_fetcher: body-cap returns BodyTooLarge", "[url_fetcher]")
{
    TinyHttpServer srv;
    REQUIRE(srv.start());
    srv.body = std::string(4096, 'A'); // 4 KiB

    UrlFetcher::Config c = base_cfg();
    c.max_body_bytes = 512; // cap below the response size
    UrlFetcher fetcher(c);
    const FetchResult r = fetcher.fetch(srv.url("/x"));
    srv.stop();

    REQUIRE(r.status == FetchStatus::BodyTooLarge);
}

TEST_CASE("url_fetcher: HTTP error surfaces status code", "[url_fetcher]")
{
    TinyHttpServer srv;
    REQUIRE(srv.start());
    srv.status_code = 503;
    srv.status_reason = "Service Unavailable";
    srv.body = "down";

    UrlFetcher fetcher(base_cfg());
    const FetchResult r = fetcher.fetch(srv.url("/x"));
    srv.stop();

    REQUIRE(r.status == FetchStatus::HttpError);
    REQUIRE(r.http_status == 503);
}

TEST_CASE("url_fetcher: invalid URL is rejected without a network call",
          "[url_fetcher]")
{
    UrlFetcher fetcher(base_cfg());
    const FetchResult r = fetcher.fetch("not-a-url");
    REQUIRE(r.status == FetchStatus::InvalidUrl);
}
