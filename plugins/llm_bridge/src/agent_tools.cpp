// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// agent_tools — built-in tools exposed to SkillAgent.
//
// See include/y_llm_bridge/agent_tool.h for the contract. Each tool
// here is intentionally tiny: parse arguments → call backend → format
// a model-friendly text payload (or an error). The agent loop appends
// the formatted text verbatim into the next role="tool" message.
//
// The "model-friendly format" we settle on is plain text with one line
// per logical record (rather than nested JSON). Three reasons:
//   * Models follow plain text more reliably than JSON in 30B-120B
//     parameter open-weights territory; nested JSON often gets
//     paraphrased back at the user.
//   * Lower token cost — JSON braces, commas, quotes inflate the body.
//   * Easier for the human operator to grep the agent log to see what
//     the model saw.
#include "y_llm_bridge/agent_tool.h"

#include "y_llm_bridge/url_fetcher.h"
#include "y_llm_bridge/utf8.h"
#include "y_llm_bridge/web_search.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <sstream>
#include <string>
#include <utility>

namespace y_llm_bridge
{
    namespace
    {
        using json = nlohmann::json;

        // Common helper: clamp text to `cap` bytes, append a "[truncated]"
        // marker when we cut. We do this in every tool so the model is told
        // when it's looking at partial content (otherwise it tends to
        // confidently quote whatever sentence the cut bisected).
        std::string clamp_with_marker(const std::string &in, std::size_t cap)
        {
            if (cap == 0)
                cap = 1;
            return utf8_clamp(in, cap, "\n[truncated]");
        }

    } // namespace

    // ----- WebSearchTool ----------------------------------------------------

    WebSearchTool::WebSearchTool(std::shared_ptr<WebSearchProvider> provider,
                                 int default_max_results,
                                 std::size_t max_chars_per_call)
        : provider_(std::move(provider)),
          default_max_results_(default_max_results > 0 ? default_max_results : 5),
          max_chars_per_call_(max_chars_per_call) {}

    std::string WebSearchTool::parameters_schema_json() const
    {
        // JSON Schema as a raw string; LlmClient parses once and embeds
        // verbatim into the request body's tools[].function.parameters.
        return R"({
  "type": "object",
  "properties": {
    "query":       { "type": "string",
                     "description": "The search query." },
    "max_results": { "type": "integer", "minimum": 1, "maximum": 10,
                     "description": "How many results to return (default 5)." }
  },
  "required": ["query"]
})";
    }

    ToolResult WebSearchTool::invoke(const std::string &arguments_json)
    {
        ToolResult out;
        if (!provider_)
        {
            out.ok = false;
            out.error_message = "web_search is not configured on this bridge";
            return out;
        }

        std::string query;
        int max_results = default_max_results_;
        if (!arguments_json.empty())
        {
            try
            {
                const auto j = json::parse(arguments_json);
                if (j.is_object())
                {
                    if (j.contains("query") && j["query"].is_string())
                    {
                        query = j["query"].get<std::string>();
                    }
                    if (j.contains("max_results"))
                    {
                        if (j["max_results"].is_number_integer())
                        {
                            max_results = j["max_results"].get<int>();
                        }
                        else if (j["max_results"].is_number_unsigned())
                        {
                            max_results = static_cast<int>(
                                j["max_results"].get<unsigned>());
                        }
                    }
                }
            }
            catch (const std::exception &e)
            {
                out.ok = false;
                out.error_message = std::string("could not parse arguments: ") +
                                    e.what();
                return out;
            }
        }

        if (query.empty())
        {
            out.ok = false;
            out.error_message = "arguments must include a non-empty 'query' string";
            return out;
        }
        if (max_results < 1)
            max_results = 1;
        if (max_results > 10)
            max_results = 10;

        const SearchResult sr = provider_->search(query, max_results);
        if (sr.status != SearchStatus::Ok)
        {
            std::ostringstream oss;
            oss << "search failed";
            switch (sr.status)
            {
            case SearchStatus::NotConfigured:
                oss << " (provider not configured)";
                break;
            case SearchStatus::Timeout:
                oss << " (timeout)";
                break;
            case SearchStatus::Unreachable:
                oss << " (backend unreachable)";
                break;
            case SearchStatus::HttpError:
                oss << " (HTTP " << sr.http_status << ")";
                break;
            case SearchStatus::MalformedResponse:
                oss << " (malformed response)";
                break;
            case SearchStatus::Blocked:
                oss << " (blocked by SSRF guard)";
                break;
            default:
                oss << " (internal)";
                break;
            }
            if (!sr.error_message.empty())
                oss << ": " << sr.error_message;
            out.ok = false;
            out.error_message = oss.str();
            return out;
        }

        if (sr.hits.empty())
        {
            out.ok = true;
            out.content = "No results.";
            return out;
        }

        // Plain-text formatter: numbered, one result per block. Title and
        // URL are forced onto their own lines so quoting them stays cheap
        // for the model. Snippet trimmed to a few hundred chars per hit so
        // five results don't blow the budget by themselves.
        std::ostringstream oss;
        oss << "Search results for: " << query << "\n";
        int idx = 0;
        for (const auto &h : sr.hits)
        {
            ++idx;
            oss << "\n[" << idx << "] " << (h.title.empty() ? "(no title)" : h.title)
                << "\nURL: " << (h.url.empty() ? "(none)" : h.url) << "\n";
            if (!h.content.empty())
            {
                constexpr std::size_t kPerHitSnippetCap = 400;
                oss << utf8_clamp(h.content, kPerHitSnippetCap, "…") << "\n";
            }
        }
        out.ok = true;
        out.content = clamp_with_marker(oss.str(), max_chars_per_call_);
        return out;
    }

    // ----- CurrentTimeTool --------------------------------------------------

    CurrentTimeTool::CurrentTimeTool(NowFn now_fn)
        : now_fn_(now_fn ? std::move(now_fn)
                         : []()
                      { return std::chrono::system_clock::now(); }) {}

    std::string CurrentTimeTool::parameters_schema_json() const
    {
        // No arguments. The agent calls this nullary; we accept an empty
        // object or an empty string indistinguishably.
        return R"({
  "type": "object",
  "properties": {},
  "additionalProperties": false
})";
    }

    ToolResult CurrentTimeTool::invoke(const std::string & /*arguments_json*/)
    {
        ToolResult out;

        const auto now = now_fn_();
        const auto t = std::chrono::system_clock::to_time_t(now);

        // The thread-safe conversions (gmtime_r / localtime_r, or their
        // Windows spellings) from the SDK. struct tm fields use 0-indexed
        // month and years-since-1900, so we add the offsets when formatting
        // numerically.
        std::tm utc_tm{};
        std::tm loc_tm{};
        if (!agent::plugin::util::utc_time(t, utc_tm) ||
            !agent::plugin::util::local_time(t, loc_tm))
        {
            out.ok = false;
            out.error_message = "could not convert system time";
            return out;
        }

        // RFC 3339 / ISO 8601 UTC.
        char utc_buf[32] = {0};
        std::strftime(utc_buf, sizeof utc_buf, "%Y-%m-%dT%H:%M:%SZ", &utc_tm);

        // Local time with the abbreviated zone name (%Z, e.g. EDT, PDT,
        // CET). %Z is the POSIX/strftime portable spelling.
        char local_buf[64] = {0};
        std::strftime(local_buf, sizeof local_buf,
                      "%Y-%m-%d %H:%M:%S %Z", &loc_tm);

        // Weekday name from the UTC tm — keeps the answer stable across
        // operators in different timezones (the agent's reasoning about
        // "what day is it" shouldn't depend on where the bridge runs).
        static const char *kWeekdays[7] = {
            "Sunday",
            "Monday",
            "Tuesday",
            "Wednesday",
            "Thursday",
            "Friday",
            "Saturday",
        };
        const char *weekday =
            (utc_tm.tm_wday >= 0 && utc_tm.tm_wday < 7)
                ? kWeekdays[utc_tm.tm_wday]
                : "Unknown";

        // ISO week (YYYY-Www). %G/%V are strftime's ISO 8601 fields and
        // are widely available; we trust them rather than re-deriving by
        // hand.
        char iso_week[16] = {0};
        std::strftime(iso_week, sizeof iso_week, "%G-W%V", &utc_tm);

        std::ostringstream oss;
        oss << "Current time (UTC):   " << utc_buf << "\n"
            << "Current time (local): " << local_buf << "\n"
            << "Day of week:          " << weekday << "\n"
            << "ISO week:             " << iso_week << "\n"
            << "Unix timestamp:       " << static_cast<long long>(t);

        out.ok = true;
        out.content = oss.str();
        return out;
    }

    // ----- WebFetchTool -----------------------------------------------------

    WebFetchTool::WebFetchTool(std::shared_ptr<UrlFetcher> fetcher,
                               std::size_t max_chars_per_call)
        : fetcher_(std::move(fetcher)),
          max_chars_per_call_(max_chars_per_call) {}

    std::string WebFetchTool::parameters_schema_json() const
    {
        return R"({
  "type": "object",
  "properties": {
    "url": { "type": "string", "format": "uri",
             "description": "An absolute http or https URL." }
  },
  "required": ["url"]
})";
    }

    ToolResult WebFetchTool::invoke(const std::string &arguments_json)
    {
        ToolResult out;
        if (!fetcher_)
        {
            out.ok = false;
            out.error_message = "web_fetch is not configured on this bridge";
            return out;
        }

        std::string url;
        if (!arguments_json.empty())
        {
            try
            {
                const auto j = json::parse(arguments_json);
                if (j.is_object() && j.contains("url") && j["url"].is_string())
                {
                    url = j["url"].get<std::string>();
                }
            }
            catch (const std::exception &e)
            {
                out.ok = false;
                out.error_message = std::string("could not parse arguments: ") +
                                    e.what();
                return out;
            }
        }
        if (url.empty())
        {
            out.ok = false;
            out.error_message = "arguments must include a non-empty 'url' string";
            return out;
        }

        const FetchResult fr = fetcher_->fetch(url);
        if (fr.status != FetchStatus::Ok)
        {
            std::string msg = "fetch failed";
            switch (fr.status)
            {
            case FetchStatus::InvalidUrl:
                msg += " (invalid url)";
                break;
            case FetchStatus::Blocked:
                msg += " (blocked by SSRF guard)";
                break;
            case FetchStatus::UnsupportedScheme:
                msg += " (unsupported scheme)";
                break;
            case FetchStatus::Timeout:
                msg += " (timeout)";
                break;
            case FetchStatus::Unreachable:
                msg += " (unreachable)";
                break;
            case FetchStatus::HttpError:
                msg += " (HTTP " + std::to_string(fr.http_status) + ")";
                break;
            case FetchStatus::BodyTooLarge:
                msg += " (response too large)";
                break;
            case FetchStatus::TooManyRedirects:
                msg += " (too many redirects)";
                break;
            default:
                msg += " (internal)";
                break;
            }
            if (!fr.error_message.empty())
                msg += ": " + fr.error_message;
            out.ok = false;
            out.error_message = std::move(msg);
            return out;
        }

        // Reduce HTML to text whenever the server signals HTML or XML;
        // otherwise pass through verbatim (text/plain, markdown, JSON).
        const bool html = fr.content_type.find("html") != std::string::npos ||
                          fr.content_type.find("xml") != std::string::npos;
        std::string text = html
                               ? UrlFetcher::html_to_text(fr.body, max_chars_per_call_)
                               : utf8_sanitize(fr.body);

        std::ostringstream oss;
        oss << "Fetched: " << (fr.final_url.empty() ? url : fr.final_url) << "\n";
        if (!fr.content_type.empty())
        {
            oss << "Content-Type: " << fr.content_type << "\n";
        }
        oss << "---\n"
            << text;

        out.ok = true;
        out.content = clamp_with_marker(oss.str(), max_chars_per_call_);
        return out;
    }

} // namespace y_llm_bridge
