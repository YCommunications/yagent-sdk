// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillSummarize — see include/y_llm_bridge/skill_summarize.h.
#include "y_llm_bridge/skill_summarize.h"

#include "y_llm_bridge/utf8.h"

#include <algorithm>
#include <utility>

namespace y_llm_bridge
{
    namespace
    {
        std::string render_fetch_error(const FetchResult &r)
        {
            switch (r.status)
            {
            case FetchStatus::InvalidUrl:
                return "That doesn't look like a valid http:// or https:// URL.";
            case FetchStatus::Blocked:
                return "Refusing to fetch — the URL points to a private / loopback address (SSRF guard).";
            case FetchStatus::UnsupportedScheme:
                return "Only http and https URLs are supported.";
            case FetchStatus::Timeout:
                return "The URL took too long to load.";
            case FetchStatus::Unreachable:
                return "Couldn't reach that URL (DNS or connection refused).";
            case FetchStatus::HttpError:
                return "Server replied HTTP " + std::to_string(r.http_status) +
                       "; nothing to summarise.";
            case FetchStatus::BodyTooLarge:
                return "The page is larger than the configured fetch cap; "
                       "try pasting the text directly.";
            case FetchStatus::TooManyRedirects:
                return "Too many redirects while fetching that URL.";
            case FetchStatus::Internal:
            default:
                return std::string("Couldn't fetch that URL") +
                       (r.error_message.empty() ? "." : ": " + r.error_message);
            }
        }

    } // namespace

    SkillSummarize::SkillSummarize(SummarizeSkillConfig cfg,
                                   std::shared_ptr<LlmClient> llm,
                                   std::shared_ptr<UrlFetcher> fetcher)
        : cfg_(std::move(cfg)),
          llm_(std::move(llm)),
          fetcher_(std::move(fetcher)) {}

    bool SkillSummarize::handle(const agent::plugin::DeliverEvent &d,
                                const ReplyChannel &out)
    {
        agent::plugin::ReplyTextRequest reply = reply_for(d);

        const std::string input = deliver_text(d);
        if (input.empty())
        {
            reply.text = "Usage: /summarize <url-or-text>";
            return out(reply);
        }
        if (!cfg_.enabled)
        {
            reply.text = "The /summarize skill is disabled in this bridge's config.";
            return out(reply);
        }
        if (!llm_)
        {
            reply.text = kLlmClientMissing;
            return out(reply);
        }

        // Decide URL vs. inline. A single token starting with http(s):// is
        // treated as a URL; anything with whitespace, or anything that
        // doesn't parse cleanly, is forwarded as inline text.
        std::string body_text;
        std::string source_label;
        const bool looks_like_url =
            UrlFetcher::looks_like_http_url(input) &&
            input.find_first_of(" \t\r\n") == std::string::npos;
        const std::size_t cap = static_cast<std::size_t>(
            std::max(512, cfg_.inline_text_max_bytes));

        if (looks_like_url)
        {
            if (!fetcher_)
            {
                reply.text = "Internal: url_fetcher not configured.";
                return out(reply);
            }
            const FetchResult fr = fetcher_->fetch(input);
            if (fr.status != FetchStatus::Ok)
            {
                reply.text = render_fetch_error(fr);
                return out(reply);
            }
            // Convert HTML to text if the server says it's HTML; otherwise
            // forward the body verbatim (text/plain, application/json,
            // markdown, etc.). Either way we cap at inline_text_max_bytes
            // before the prompt is built.
            const bool html =
                fr.content_type.find("html") != std::string::npos ||
                fr.content_type.find("xml") != std::string::npos;
            body_text = html ? UrlFetcher::html_to_text(fr.body, cap)
                             : utf8_prefix(utf8_sanitize(fr.body), cap);
            source_label = "URL: " + fr.final_url;
        }
        else
        {
            body_text = utf8_prefix(utf8_sanitize(input), cap);
            source_label = "Inline text";
        }

        if (body_text.empty())
        {
            reply.text = "Nothing to summarise — the source was empty after stripping tags/whitespace.";
            return out(reply);
        }

        ChatCompletionRequest req;
        req.max_tokens = cfg_.max_tokens;
        req.temperature = cfg_.temperature;
        req.messages.push_back({"system", cfg_.system_prompt});
        // Include the source label as a hint to the model — useful when
        // the body is a URL fetch and the user wants the summary framed
        // around that page.
        req.messages.push_back(
            {"user", source_label + "\n\n---\n" + body_text});

        const ChatCompletionResult res = llm_->chat_completion(req);
        return reply_llm_result(out, reply, res, kLlmUnreachableShort,
                                kLlmTimeoutShort);
    }

} // namespace y_llm_bridge
