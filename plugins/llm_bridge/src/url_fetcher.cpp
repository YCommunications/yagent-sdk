// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// url_fetcher — see include/y_llm_bridge/url_fetcher.h.
#include "y_llm_bridge/url_fetcher.h"

#include "y_llm_bridge/utf8.h"

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string_view>
#include <vector>

// inet_pton / inet_ntop, getaddrinfo and the sockaddr types. On Windows
// <curl/curl.h> has already included Winsock (<winsock2.h>, <ws2tcpip.h>),
// which declares them; macOS and Linux have them in these headers.
#if __has_include(<arpa/inet.h>)
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace y_llm_bridge
{
    namespace
    {
        std::once_flag g_curl_init_once;

        void ensure_curl_init()
        {
            std::call_once(g_curl_init_once, []
                           { curl_global_init(CURL_GLOBAL_DEFAULT); });
        }

        // CURLOPT_WRITEFUNCTION sink that bounds the body to `cap` bytes. If
        // the cap is exceeded, returning anything other than `size*nmemb`
        // causes libcurl to abort the transfer with CURLE_WRITE_ERROR — we
        // surface that as FetchStatus::BodyTooLarge upstream.
        struct WriteCtx
        {
            std::string *sink;
            std::size_t cap;
            bool overflowed = false;
        };

        std::size_t write_to_string(char *ptr, std::size_t size, std::size_t nmemb,
                                    void *userdata)
        {
            const std::size_t total = size * nmemb;
            auto *ctx = static_cast<WriteCtx *>(userdata);
            if (ctx->sink->size() + total > ctx->cap)
            {
                // Take what fits, mark overflow, and stop the transfer.
                const std::size_t remaining =
                    ctx->cap > ctx->sink->size() ? ctx->cap - ctx->sink->size() : 0;
                ctx->sink->append(ptr, remaining);
                ctx->overflowed = true;
                return 0; // signals CURLE_WRITE_ERROR to libcurl
            }
            ctx->sink->append(ptr, total);
            return total;
        }

        // CURLOPT_HEADERFUNCTION — capture the most recent Content-Type only.
        struct HeaderCtx
        {
            std::string content_type;
        };
        std::size_t capture_header(char *ptr, std::size_t size, std::size_t nmemb,
                                   void *userdata)
        {
            const std::size_t total = size * nmemb;
            auto *ctx = static_cast<HeaderCtx *>(userdata);
            std::string_view line(ptr, total);
            constexpr std::string_view kKey = "content-type:";
            if (line.size() > kKey.size())
            {
                std::string lower;
                lower.reserve(kKey.size());
                for (std::size_t i = 0; i < kKey.size() && i < line.size(); ++i)
                {
                    lower.push_back(static_cast<char>(
                        std::tolower(static_cast<unsigned char>(line[i]))));
                }
                if (lower == kKey)
                {
                    std::string_view rest = line.substr(kKey.size());
                    // Trim whitespace and trailing CRLF.
                    while (!rest.empty() &&
                           (rest.front() == ' ' || rest.front() == '\t'))
                    {
                        rest.remove_prefix(1);
                    }
                    while (!rest.empty() &&
                           (rest.back() == '\r' || rest.back() == '\n' ||
                            rest.back() == ' ' || rest.back() == '\t'))
                    {
                        rest.remove_suffix(1);
                    }
                    ctx->content_type.assign(rest.data(), rest.size());
                }
            }
            return total;
        }

        // The text form of a sockaddr's address (inet_ntop), or "".
        std::string address_text(int family, const void *sa)
        {
            char buf[INET6_ADDRSTRLEN] = {0};
            const void *raw = nullptr;
            if (family == AF_INET)
                raw = &static_cast<const sockaddr_in *>(sa)->sin_addr;
            else if (family == AF_INET6)
                raw = &static_cast<const sockaddr_in6 *>(sa)->sin6_addr;
            return raw && inet_ntop(family, raw, buf, sizeof buf) ? std::string(buf) : std::string();
        }

        // Every address `host` (a name or an IP literal) resolves to; empty
        // when it does not resolve.
        std::vector<std::string> resolve_host(const std::string &host)
        {
            std::vector<std::string> out;
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo *res = nullptr;
            if (host.empty() || getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0)
                return out;
            for (const addrinfo *ai = res; ai; ai = ai->ai_next)
            {
                std::string a = address_text(ai->ai_family, ai->ai_addr);
                if (!a.empty())
                    out.push_back(std::move(a));
            }
            freeaddrinfo(res);
            return out;
        }

        // The host of a URL, without an IPv6 literal's brackets or zone;
        // "" when it does not parse.
        std::string url_host(const std::string &url, unsigned int flags = 0)
        {
            std::string host;
            CURLU *u = curl_url();
            if (!u)
                return host;
            char *h = nullptr;
            if (curl_url_set(u, CURLUPART_URL, url.c_str(), flags) == CURLUE_OK &&
                curl_url_get(u, CURLUPART_HOST, &h, 0) == CURLUE_OK && h)
                host = h;
            curl_free(h);
            curl_url_cleanup(u);
            if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
                host = host.substr(1, host.size() - 2);
            if (const auto zone = host.find('%'); zone != std::string::npos)
                host.resize(zone);
            return host;
        }

        // The addresses of every proxy the environment names (curl reads
        // http_proxy, https_proxy / HTTPS_PROXY and all_proxy / ALL_PROXY).
        // A proxy is often on the local network itself, so these are the
        // private addresses the socket check lets through.
        std::vector<std::string> proxy_addresses()
        {
            std::vector<std::string> out;
            for (const char *name : {"http_proxy", "https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"})
            {
                const char *v = std::getenv(name);
                if (!v || !*v)
                    continue;
                for (auto &a : resolve_host(url_host(v, CURLU_NON_SUPPORT_SCHEME | CURLU_GUESS_SCHEME)))
                    out.push_back(std::move(a));
            }
            return out;
        }

        // Resolve and check every address before pinning the transfer. A proxy
        // may use a different resolver, so it gets a checked numeric destination.
        FetchStatus check_target(const std::string &url, std::vector<std::string> &addrs,
                                 std::string &why)
        {
            const std::string host = url_host(url);
            if (host.empty())
            {
                why = "URL host could not be parsed";
                return FetchStatus::InvalidUrl;
            }
            addrs = resolve_host(host);
            if (addrs.empty())
            {
                why = "unreachable: could not resolve host " + host;
                return FetchStatus::Unreachable;
            }
            for (const auto &a : addrs)
            {
                if (UrlFetcher::is_blocked_ip(a))
                {
                    why = "URL host resolves to a blocked address range";
                    return FetchStatus::Blocked;
                }
            }
            return FetchStatus::Ok;
        }

        // Check the socket destination as well. Guarded requests pin the
        // origin to a validated numeric address, so only configured proxies
        // need a private socket address here.
        struct OpenSocketCtx
        {
            bool allow_private_hosts = false;
            bool blocked = false;                 // set when we returned BAD
            std::vector<std::string> proxy_addrs; // let through: see proxy_addresses
        };

        curl_socket_t open_socket_callback(void *userdata, curlsocktype /*purpose*/,
                                           struct curl_sockaddr *addr)
        {
            auto *ctx = static_cast<OpenSocketCtx *>(userdata);
            if (!ctx->allow_private_hosts)
            {
                const std::string a = address_text(addr->family, &addr->addr);
                if (!a.empty() && UrlFetcher::is_blocked_ip(a) &&
                    std::find(ctx->proxy_addrs.begin(), ctx->proxy_addrs.end(), a) ==
                        ctx->proxy_addrs.end())
                {
                    ctx->blocked = true;
                    return CURL_SOCKET_BAD;
                }
            }
            return socket(addr->family, addr->socktype, addr->protocol);
        }

        // Convert "..." plus the most common HTML entities back to text.
        std::string decode_entities(std::string in)
        {
            static const std::pair<std::string, std::string> kEntities[] = {
                {"&amp;", "&"},
                {"&lt;", "<"},
                {"&gt;", ">"},
                {"&quot;", "\""},
                {"&apos;", "'"},
                {"&#39;", "'"},
                {"&nbsp;", " "},
            };
            for (const auto &[from, to] : kEntities)
            {
                std::size_t pos = 0;
                while ((pos = in.find(from, pos)) != std::string::npos)
                {
                    in.replace(pos, from.size(), to);
                    pos += to.size();
                }
            }
            return in;
        }

    } // namespace

    UrlFetcher::UrlFetcher(Config cfg) : cfg_(std::move(cfg))
    {
        ensure_curl_init();
    }

    bool UrlFetcher::looks_like_http_url(const std::string &url)
    {
        auto starts_with_ci = [&](std::string_view prefix)
        {
            if (url.size() < prefix.size())
                return false;
            for (std::size_t i = 0; i < prefix.size(); ++i)
            {
                const char a =
                    static_cast<char>(std::tolower(static_cast<unsigned char>(url[i])));
                if (a != prefix[i])
                    return false;
            }
            return true;
        };
        if (!starts_with_ci("http://") && !starts_with_ci("https://"))
        {
            return false;
        }
        // Must have a non-empty host component after the scheme.
        const std::size_t scheme_end = url.find("://");
        if (scheme_end == std::string::npos)
            return false;
        const std::size_t host_start = scheme_end + 3;
        if (host_start >= url.size())
            return false;
        // Reject whitespace anywhere — URLs with embedded spaces are
        // almost always pasted prose, not a real URL.
        for (char c : url)
        {
            if (std::isspace(static_cast<unsigned char>(c)))
                return false;
        }
        const char host_first = url[host_start];
        if (host_first == '/' || host_first == '?' || host_first == '#')
        {
            return false;
        }
        return true;
    }

    bool UrlFetcher::is_blocked_ip(const std::string &ip_literal)
    {
        // IPv4 first.
        in_addr v4{};
        if (inet_pton(AF_INET, ip_literal.c_str(), &v4) == 1)
        {
            const std::uint32_t a = ntohl(v4.s_addr);
            const std::uint8_t b0 = static_cast<std::uint8_t>((a >> 24) & 0xFF);
            const std::uint8_t b1 = static_cast<std::uint8_t>((a >> 16) & 0xFF);
            if (b0 == 0)
                return true; // 0.0.0.0/8
            if (b0 == 10)
                return true; // 10.0.0.0/8
            if (b0 == 100 && (b1 & 0xC0) == 64)
                return true; // 100.64.0.0/10 shared (CGNAT, tailnets)
            if (b0 == 127)
                return true; // 127.0.0.0/8 loopback
            if (b0 == 169 && b1 == 254)
                return true; // 169.254.0.0/16 link-local
            if (b0 == 172 && b1 >= 16 && b1 <= 31)
                return true; // 172.16.0.0/12
            if (b0 == 192 && b1 == 168)
                return true; // 192.168.0.0/16
            if (b0 == 198 && (b1 & 0xFE) == 18)
                return true; // 198.18.0.0/15 benchmarking
            if (b0 >= 224)
                return true; // 224.0.0.0/4 multicast + reserved
            return false;
        }
        // IPv6.
        in6_addr v6{};
        if (inet_pton(AF_INET6, ip_literal.c_str(), &v6) == 1)
        {
            // Unwrap v4-mapped (::ffff:a.b.c.d) and re-check as v4.
            bool v4_mapped = true;
            for (int i = 0; i < 10; ++i)
                if (v6.s6_addr[i] != 0)
                    v4_mapped = false;
            if (v4_mapped &&
                v6.s6_addr[10] == 0xff && v6.s6_addr[11] == 0xff)
            {
                char buf[INET_ADDRSTRLEN] = {0};
                in_addr inner{};
                std::memcpy(&inner, &v6.s6_addr[12], 4);
                if (inet_ntop(AF_INET, &inner, buf, sizeof buf))
                {
                    return is_blocked_ip(buf);
                }
            }
            // ::1 loopback
            bool is_loopback = true;
            for (int i = 0; i < 15; ++i)
                if (v6.s6_addr[i] != 0)
                    is_loopback = false;
            if (is_loopback && v6.s6_addr[15] == 1)
                return true;
            // :: unspecified
            bool is_unspec = true;
            for (int i = 0; i < 16; ++i)
                if (v6.s6_addr[i] != 0)
                    is_unspec = false;
            if (is_unspec)
                return true;
            // fc00::/7 unique local
            if ((v6.s6_addr[0] & 0xFE) == 0xFC)
                return true;
            // fe80::/10 link-local
            if (v6.s6_addr[0] == 0xFE && (v6.s6_addr[1] & 0xC0) == 0x80)
                return true;
            // ff00::/8 multicast
            if (v6.s6_addr[0] == 0xFF)
                return true;
            return false;
        }
        // Not a recognisable IP literal — be conservative and block.
        return true;
    }

    std::string UrlFetcher::html_to_text(const std::string &html,
                                         std::size_t max_bytes)
    {
        // Drop <script>...</script> and <style>...</style> blocks (case
        // insensitive). A minimal state machine is enough; we are NOT
        // building a parser, just trying to keep boilerplate out of the
        // model's context window.
        auto strip_block = [&](std::string s, std::string_view open_tag,
                               std::string_view close_tag)
        {
            std::string out;
            out.reserve(s.size());
            std::size_t i = 0;
            while (i < s.size())
            {
                // Case-insensitive match for open_tag at position i.
                bool match = (i + open_tag.size() <= s.size());
                for (std::size_t k = 0; match && k < open_tag.size(); ++k)
                {
                    const char a = static_cast<char>(
                        std::tolower(static_cast<unsigned char>(s[i + k])));
                    if (a != open_tag[k])
                        match = false;
                }
                if (match)
                {
                    // Skip until close_tag (case-insensitive).
                    std::size_t j = i + open_tag.size();
                    while (j + close_tag.size() <= s.size())
                    {
                        bool m2 = true;
                        for (std::size_t k = 0; m2 && k < close_tag.size(); ++k)
                        {
                            const char a = static_cast<char>(
                                std::tolower(static_cast<unsigned char>(s[j + k])));
                            if (a != close_tag[k])
                                m2 = false;
                        }
                        if (m2)
                        {
                            j += close_tag.size();
                            break;
                        }
                        ++j;
                    }
                    i = j;
                }
                else
                {
                    out.push_back(s[i++]);
                }
            }
            return out;
        };
        std::string stripped = strip_block(html, "<script", "</script>");
        stripped = strip_block(stripped, "<style", "</style>");

        // Drop everything else inside angle brackets.
        std::string no_tags;
        no_tags.reserve(stripped.size());
        bool inside_tag = false;
        for (char c : stripped)
        {
            if (inside_tag)
            {
                if (c == '>')
                    inside_tag = false;
                continue;
            }
            if (c == '<')
            {
                inside_tag = true;
                continue;
            }
            no_tags.push_back(c);
        }

        no_tags = decode_entities(std::move(no_tags));

        // Collapse runs of whitespace; preserve at most one newline.
        std::string out;
        out.reserve(no_tags.size());
        bool last_was_space = false;
        bool last_was_newline = false;
        for (char c : no_tags)
        {
            if (c == '\r')
                continue;
            if (c == '\n')
            {
                if (!last_was_newline)
                {
                    if (last_was_space && !out.empty())
                        out.pop_back();
                    out.push_back('\n');
                    last_was_newline = true;
                    last_was_space = false;
                }
                continue;
            }
            if (std::isspace(static_cast<unsigned char>(c)))
            {
                if (!last_was_space && !last_was_newline)
                {
                    out.push_back(' ');
                    last_was_space = true;
                }
                continue;
            }
            out.push_back(c);
            last_was_space = false;
            last_was_newline = false;
        }
        // Trim leading whitespace.
        std::size_t start = 0;
        while (start < out.size() &&
               std::isspace(static_cast<unsigned char>(out[start])))
        {
            ++start;
        }
        if (start)
            out.erase(0, start);
        while (!out.empty() &&
               std::isspace(static_cast<unsigned char>(out.back())))
        {
            out.pop_back();
        }

        // The page's bytes are copied through as-is, and nothing guarantees
        // they are UTF-8 (a windows-1251 or ISO-8859-1 page is not) — and a
        // plain byte cut would split a character anyway. Either would make
        // the next LLM request unserializable.
        return utf8_clamp(utf8_sanitize(out), max_bytes, "\n[truncated]");
    }

    FetchResult UrlFetcher::fetch(const std::string &url)
    {
        FetchResult out;

        if (!looks_like_http_url(url))
        {
            out.status = FetchStatus::InvalidUrl;
            out.error_message = "URL must be a plain http:// or https:// link";
            return out;
        }

        CURL *curl = curl_easy_init();
        if (!curl)
        {
            out.status = FetchStatus::Internal;
            out.error_message = "curl_easy_init failed";
            return out;
        }

        WriteCtx wctx{&out.body, static_cast<std::size_t>(
                                     std::max(1, cfg_.max_body_bytes))};
        HeaderCtx hctx;
        OpenSocketCtx octx{cfg_.allow_private_hosts, false, {}};
        if (!cfg_.allow_private_hosts)
            octx.proxy_addrs = proxy_addresses();
        char err_buf[CURL_ERROR_SIZE] = {0};

        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, capture_header);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, open_socket_callback);
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, &octx);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        // Redirects are followed below, one hop at a time, so check_target
        // sees every target (curl's own following would not stop for it).
        // Older Ubuntu libcurl headers do not expose the *_STR options yet.
        // Keep the same http/https-only behavior by falling back to the older
        // bitmask APIs when building against those releases.
#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
        curl_easy_setopt(curl, CURLOPT_USERAGENT,
                         cfg_.user_agent.empty() ? "y-llm-bridge/0.1.0"
                                                 : cfg_.user_agent.c_str());
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, ""); // libcurl-decoded
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, err_buf);
        if (!cfg_.allow_private_hosts && curl_easy_setopt(curl, CURLOPT_HTTPPROXYTUNNEL, 1L) != CURLE_OK)
        {
            curl_easy_cleanup(curl);
            out.status = FetchStatus::Internal;
            out.error_message = "could not enable a pinned proxy tunnel";
            return out;
        }

        // timeout_seconds covers the whole redirect chain, as it did when
        // curl followed it.
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(std::max(1, cfg_.timeout_seconds));
        std::string current = url;
        CURLcode rc = CURLE_OK;
        long http_code = 0;
        using CurlList = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;
        CurlList pinned(nullptr, curl_slist_free_all);
        for (int hop = 0;; ++hop)
        {
            std::vector<std::string> addrs;
            if (!cfg_.allow_private_hosts)
            {
                std::string why;
                const FetchStatus st = check_target(current, addrs, why);
                if (st != FetchStatus::Ok)
                {
                    curl_easy_cleanup(curl);
                    out.body.clear();
                    out.final_url = current;
                    out.status = st;
                    out.error_message = why;
                    return out;
                }
            }
            rc = curl_easy_setopt(curl, CURLOPT_URL, current.c_str());
            if (rc != CURLE_OK)
                break;
            std::size_t address_index = 0;
            do
            {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      deadline - std::chrono::steady_clock::now())
                                      .count();
                if (left <= 0)
                {
                    rc = CURLE_OPERATION_TIMEDOUT;
                    break;
                }
                out.body.clear();
                wctx.overflowed = false;
                hctx.content_type.clear();
                err_buf[0] = '\0';
                if (!addrs.empty())
                {
                    const auto &addr = addrs[address_index];
                    // Empty match fields apply to this URL. An empty target
                    // port keeps the original port. libcurl keeps the original
                    // HTTP Host, TLS SNI and certificate verification name.
                    const std::string authority = addr.find(':') == std::string::npos
                                                      ? addr
                                                      : "[" + addr + "]";
                    const std::string entry = "::" + authority + ":";
                    CurlList pin(curl_slist_append(nullptr, entry.c_str()), curl_slist_free_all);
                    rc = pin ? curl_easy_setopt(curl, CURLOPT_CONNECT_TO, pin.get())
                             : CURLE_OUT_OF_MEMORY;
                    if (rc != CURLE_OK)
                        break;
                    pinned = std::move(pin);
                }
                rc = curl_easy_perform(curl);
            } while (rc == CURLE_COULDNT_CONNECT && !octx.blocked && ++address_index < addrs.size());
            http_code = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
            if (rc != CURLE_OK || http_code < 300 || http_code >= 400)
                break;
            char *next = nullptr;
            curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &next);
            if (!next)
                break; // a 3xx without a Location is the response
            if (hop >= std::max(0, cfg_.max_redirects))
            {
                rc = CURLE_TOO_MANY_REDIRECTS;
                break;
            }
            std::string target(next);
            if (!looks_like_http_url(target))
            {
                rc = CURLE_UNSUPPORTED_PROTOCOL;
                break;
            }
            current = std::move(target);
        }
        char *final_url = nullptr;
        curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &final_url);
        if (final_url)
            out.final_url.assign(final_url);
        out.content_type = std::move(hctx.content_type);
        out.http_status = static_cast<int>(http_code);

        curl_easy_cleanup(curl);

        if (rc != CURLE_OK)
        {
            const char *msg = err_buf[0] ? err_buf : curl_easy_strerror(rc);
            if (octx.blocked)
            {
                out.status = FetchStatus::Blocked;
                out.error_message = "URL host resolves to a blocked address range";
                return out;
            }
            if (wctx.overflowed)
            {
                out.status = FetchStatus::BodyTooLarge;
                out.error_message = "response body exceeded max_body_bytes";
                return out;
            }
            switch (rc)
            {
            case CURLE_OPERATION_TIMEDOUT:
                out.status = FetchStatus::Timeout;
                out.error_message = std::string("fetch timeout: ") + msg;
                return out;
            case CURLE_UNSUPPORTED_PROTOCOL:
                out.status = FetchStatus::UnsupportedScheme;
                out.error_message = std::string("unsupported scheme: ") + msg;
                return out;
            case CURLE_TOO_MANY_REDIRECTS:
                out.status = FetchStatus::TooManyRedirects;
                out.error_message = std::string("redirect chain exceeded: ") + msg;
                return out;
            case CURLE_COULDNT_RESOLVE_HOST:
            case CURLE_COULDNT_CONNECT:
                out.status = FetchStatus::Unreachable;
                out.error_message = std::string("unreachable: ") + msg;
                return out;
            default:
                out.status = FetchStatus::Internal;
                out.error_message = std::string("libcurl error: ") + msg;
                return out;
            }
        }
        if (http_code < 200 || http_code >= 300)
        {
            out.status = FetchStatus::HttpError;
            out.error_message = "HTTP " + std::to_string(http_code);
            return out;
        }
        out.status = FetchStatus::Ok;
        return out;
    }

} // namespace y_llm_bridge
