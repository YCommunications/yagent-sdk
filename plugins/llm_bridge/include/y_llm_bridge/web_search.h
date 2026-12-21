// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// web_search — pluggable web search backend for the agent skill.
//
// The agent currently ships with a single concrete provider —
// SearxngProvider — but the abstract base WebSearchProvider exists so
// future providers (Brave Search API, DuckDuckGo HTML scraper, an
// internal corporate search endpoint, …) can drop in without touching
// SkillAgent or WebSearchTool.
//
// Why SearXNG is the default:
//   * Self-hosted, keyless — operators run their own instance and
//     control privacy. The bridge points at http://localhost:8888 or
//     similar with `format=json` in the search URL.
//   * Aggregates many engines. One config → results from Google,
//     Bing, Brave, DuckDuckGo, Wikipedia, etc.
//   * Stable JSON contract: `{results: [{title, url, content, ...}]}`.
//
// Threading: providers must be internally thread-safe — every fetch()
// pins its own libcurl easy handle (inherited from UrlFetcher).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace y_llm_bridge
{
    class UrlFetcher;

    enum class SearchStatus : std::uint8_t
    {
        Ok = 0,
        NotConfigured = 1, // provider needs base_url/api_key the operator did not set
        Unreachable = 2,   // network/DNS/socket error
        Timeout = 3,
        HttpError = 4,         // 4xx/5xx from the search backend
        MalformedResponse = 5, // 2xx with a body we couldn't parse
        Blocked = 6,           // SSRF guard rejected the URL
        Internal = 99,
    };

    // One hit. Mirrors the SearXNG JSON shape minus the bits we don't use
    // (engine, score, parsed_url, …). content holds the snippet/description
    // the engine showed under each result.
    struct SearchHit
    {
        std::string title;
        std::string url;
        std::string content; // snippet
    };

    struct SearchResult
    {
        SearchStatus status = SearchStatus::Internal;
        int http_status = 0; // populated for HttpError
        std::vector<SearchHit> hits;
        std::string error_message;
    };

    class WebSearchProvider
    {
    public:
        virtual ~WebSearchProvider() = default;

        // Issue one search. Implementations return at most `max_results`
        // hits (a soft cap — most backends respect it but a few oversize
        // and we trim client-side). Empty query → SearchStatus::Internal
        // with an explanatory error_message.
        virtual SearchResult search(const std::string &query,
                                    int max_results) = 0;

        // Short identifier for the search backend.
        virtual std::string provider_name() const = 0;
    };

    // SearXNG provider — POSTs would also work, but most SearXNG instances
    // are happy with GET /search?q=...&format=json. The user_agent and
    // timeouts come from WebSearchConfig.
    class SearxngProvider final : public WebSearchProvider
    {
    public:
        struct Config
        {
            std::string base_url; // e.g. http://localhost:8888
            std::string user_agent = "y-llm-bridge/0.1.0";
            int timeout_seconds = 15;
            int max_body_bytes = 512 * 1024;
            // SearXNG is most commonly deployed on a private host. The
            // bridge's SSRF guard would normally reject that, so this
            // provider is allowed to lower the bar — and only for the
            // configured base_url, never for arbitrary URLs.
            bool allow_private_hosts = true;
        };

        explicit SearxngProvider(Config cfg);

        SearchResult search(const std::string &query, int max_results) override;
        std::string provider_name() const override { return "searxng"; }

        // Build the absolute GET URL for a given query/result-count. Pure,
        // exposed for testing — no I/O.
        static std::string build_search_url(const std::string &base_url,
                                            const std::string &query,
                                            int max_results);

        // Parse a SearXNG JSON response body into hits. Pure, exposed for
        // testing without standing up a fixture server.
        static SearchResult parse_response(const std::string &body,
                                           int max_results);

    private:
        Config cfg_;
        std::shared_ptr<UrlFetcher> fetcher_;
    };

} // namespace y_llm_bridge
