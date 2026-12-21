// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// url_fetcher — small libcurl-easy wrapper used by SkillSummarize to
// pull a web page (or any text-ish HTTP resource) into memory before
// handing it to the model.
//
// Why it exists as its own class:
//   * Centralises the SSRF guard. Every libcurl call that follows a
//     user-supplied URL goes through CURLOPT_OPENSOCKETFUNCTION here
//     so the loopback / RFC1918 / link-local block lives in exactly
//     one place (testable, auditable).
//   * Caps body size, redirect depth, and total transfer time before
//     the LLM ever sees the bytes. Plain HTTP/HTTPS only; the scheme
//     allow-list is enforced by CURLOPT_PROTOCOLS_STR (or
//     CURLOPT_PROTOCOLS on older libcurl).
//   * Strips simple HTML to text inline so callers don't need to drag
//     in a heavyweight HTML parser.
//
// Threading: thread-safe by construction — every fetch() pins its own
// CURL easy handle and the class itself is immutable after
// construction. libcurl global init is shared with LlmClient via a
// once_flag in the implementation.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace y_llm_bridge
{
    enum class FetchStatus : std::uint8_t
    {
        Ok = 0,
        InvalidUrl = 1, // not http(s) / unparseable
        Blocked = 2,    // SSRF guard rejected the resolved IP
        Timeout = 3,
        Unreachable = 4,  // connection refused / DNS failure
        HttpError = 5,    // 4xx/5xx
        BodyTooLarge = 6, // exceeded url_max_body_bytes
        TooManyRedirects = 7,
        UnsupportedScheme = 8,
        Internal = 99,
    };

    struct FetchResult
    {
        FetchStatus status = FetchStatus::Internal;
        int http_status = 0;       // populated for HttpError
        std::string final_url;     // post-redirect
        std::string content_type;  // raw Content-Type header value
        std::string body;          // raw response body (capped)
        std::string error_message; // human-readable diagnostic
    };

    class UrlFetcher
    {
    public:
        struct Config
        {
            int timeout_seconds = 30;
            int max_body_bytes = 1024 * 1024; // 1 MiB
            int max_redirects = 3;
            bool allow_private_hosts = false; // SSRF guard
            std::string user_agent = "y-llm-bridge/0.1.0";
        };

        explicit UrlFetcher(Config cfg);
        virtual ~UrlFetcher() = default;

        UrlFetcher(const UrlFetcher &) = delete;
        UrlFetcher &operator=(const UrlFetcher &) = delete;

        // Issue one HTTP(S) GET. Virtual for tests that want to inject a
        // canned response without standing up a real fixture server.
        virtual FetchResult fetch(const std::string &url);

        const Config &config() const { return cfg_; }

        // Static helpers exposed for unit testing the guard logic
        // independently of libcurl.

        // Returns true if the URL parses as a plain http:// or https://
        // absolute URL with a non-empty host. Otherwise false.
        static bool looks_like_http_url(const std::string &url);

        // Returns true if the given printable IP literal sits inside a
        // range we never want a user-supplied URL to dereference: loopback,
        // private (RFC1918), link-local, multicast, reserved, or v6
        // analogues. Operates on IP literals only — caller has already
        // resolved the host. v4-mapped v6 addresses are unwrapped.
        static bool is_blocked_ip(const std::string &ip_literal);

        // Reduce HTML to plain text. Removes <script>/<style> blocks, all
        // tags, and decodes a small set of common entities. Whitespace is
        // collapsed. Output size is capped at `max_bytes`. Not a real HTML
        // parser — good enough for summarisation, never used for
        // security-sensitive purposes.
        static std::string html_to_text(const std::string &html, std::size_t max_bytes);

    protected:
        Config cfg_;
    };
} // namespace y_llm_bridge
