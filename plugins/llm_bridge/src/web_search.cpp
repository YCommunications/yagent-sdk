// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// web_search — see include/y_llm_bridge/web_search.h.
#include "y_llm_bridge/web_search.h"

#include "y_llm_bridge/url_fetcher.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <utility>

namespace y_llm_bridge
{
    namespace
    {
        using json = nlohmann::json;

        // Percent-encode every byte that isn't an unreserved character per
        // RFC 3986 §2.3. We don't pull a libcurl dep in here because we already
        // link libcurl indirectly — but a small inline routine keeps the
        // dependency surface obvious and lets us test parse_response without
        // running the network.
        std::string percent_encode(const std::string &in)
        {
            static const char *hex = "0123456789ABCDEF";
            std::string out;
            out.reserve(in.size() * 3 / 2);
            for (unsigned char c : in)
            {
                const bool unreserved =
                    (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                    c == '~';
                if (unreserved)
                {
                    out.push_back(static_cast<char>(c));
                }
                else
                {
                    out.push_back('%');
                    out.push_back(hex[(c >> 4) & 0x0F]);
                    out.push_back(hex[c & 0x0F]);
                }
            }
            return out;
        }

        // Trim trailing slashes from the configured base URL so we don't end
        // up with double slashes in the constructed search URL.
        std::string strip_trailing_slashes(std::string s)
        {
            while (!s.empty() && s.back() == '/')
                s.pop_back();
            return s;
        }

    } // namespace

    SearxngProvider::SearxngProvider(Config cfg) : cfg_(std::move(cfg))
    {
        UrlFetcher::Config ufc;
        ufc.timeout_seconds = cfg_.timeout_seconds;
        ufc.max_body_bytes = cfg_.max_body_bytes;
        ufc.max_redirects = 3;
        ufc.allow_private_hosts = cfg_.allow_private_hosts;
        ufc.user_agent = cfg_.user_agent;
        fetcher_ = std::make_shared<UrlFetcher>(std::move(ufc));
    }

    std::string SearxngProvider::build_search_url(const std::string &base_url,
                                                  const std::string &query,
                                                  int max_results)
    {
        std::string out = strip_trailing_slashes(base_url);
        out.append("/search?format=json&safesearch=1&q=");
        out.append(percent_encode(query));
        // SearXNG supports `&pageno=N` for pagination but no native cap on
        // result count — we trim client-side after parsing.
        (void)max_results;
        return out;
    }

    SearchResult SearxngProvider::parse_response(const std::string &body,
                                                 int max_results)
    {
        SearchResult out;
        if (body.empty())
        {
            out.status = SearchStatus::MalformedResponse;
            out.error_message = "empty response body";
            return out;
        }

        json j;
        try
        {
            j = json::parse(body);
        }
        catch (const std::exception &e)
        {
            out.status = SearchStatus::MalformedResponse;
            out.error_message = std::string("response was not JSON: ") + e.what();
            return out;
        }

        if (!j.is_object() || !j.contains("results") || !j["results"].is_array())
        {
            out.status = SearchStatus::MalformedResponse;
            out.error_message = "response missing 'results' array";
            return out;
        }

        const int cap = max_results > 0 ? max_results : 5;
        for (const auto &r : j["results"])
        {
            if (!r.is_object())
                continue;
            SearchHit hit;
            if (r.contains("title") && r["title"].is_string())
            {
                hit.title = r["title"].get<std::string>();
            }
            if (r.contains("url") && r["url"].is_string())
            {
                hit.url = r["url"].get<std::string>();
            }
            if (r.contains("content") && r["content"].is_string())
            {
                hit.content = r["content"].get<std::string>();
            }
            // A hit with neither a title nor a URL is useless to the
            // model; drop it so the model isn't asked to reason about
            // empty rows.
            if (hit.title.empty() && hit.url.empty())
                continue;
            out.hits.push_back(std::move(hit));
            if (static_cast<int>(out.hits.size()) >= cap)
                break;
        }

        out.status = SearchStatus::Ok;
        return out;
    }

    SearchResult SearxngProvider::search(const std::string &query, int max_results)
    {
        SearchResult out;
        if (cfg_.base_url.empty())
        {
            out.status = SearchStatus::NotConfigured;
            out.error_message = "web_search.base_url is not set in bridge config";
            return out;
        }
        if (query.empty())
        {
            out.status = SearchStatus::Internal;
            out.error_message = "empty query";
            return out;
        }
        if (!fetcher_)
        {
            out.status = SearchStatus::Internal;
            out.error_message = "url fetcher not initialised";
            return out;
        }

        const std::string url = build_search_url(cfg_.base_url, query, max_results);
        const FetchResult fr = fetcher_->fetch(url);

        if (fr.status != FetchStatus::Ok)
        {
            switch (fr.status)
            {
            case FetchStatus::Timeout:
                out.status = SearchStatus::Timeout;
                break;
            case FetchStatus::Unreachable:
            case FetchStatus::InvalidUrl:
            case FetchStatus::UnsupportedScheme:
                out.status = SearchStatus::Unreachable;
                break;
            case FetchStatus::Blocked:
                out.status = SearchStatus::Blocked;
                break;
            case FetchStatus::HttpError:
                out.status = SearchStatus::HttpError;
                out.http_status = fr.http_status;
                break;
            default:
                out.status = SearchStatus::Internal;
                break;
            }
            out.error_message = fr.error_message.empty()
                                    ? std::string("search backend fetch failed")
                                    : fr.error_message;
            return out;
        }

        SearchResult parsed = parse_response(fr.body, max_results);
        if (parsed.status != SearchStatus::Ok)
        {
            return parsed;
        }
        return parsed;
    }

} // namespace y_llm_bridge
