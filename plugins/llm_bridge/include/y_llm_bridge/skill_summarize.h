// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillSummarize — the `/summarize` skill.
//
// Wire shape: peer sends "/summarize <url-or-text>".
//   * If the argument parses as a single http(s) URL, the bridge fetches
//     it through UrlFetcher (SSRF-guarded), strips HTML to text, and
//     hands that body to the model.
//   * Otherwise the argument is treated as inline text and forwarded
//     directly (capped at SummarizeSkillConfig::inline_text_max_bytes
//     to keep prompt sizes sane).
//
// Either way the model receives a [system, user] pair and the reply is
// shipped as one ReplyText. No conversation history — summaries are
// stateless by design.
#pragma once

#include "y_llm_bridge/config.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill.h"
#include "y_llm_bridge/url_fetcher.h"

#include <memory>
#include <string>

namespace y_llm_bridge
{
    class SkillSummarize final : public Skill
    {
    public:
        SkillSummarize(SummarizeSkillConfig cfg,
                       std::shared_ptr<LlmClient> llm,
                       std::shared_ptr<UrlFetcher> fetcher);

        std::string name() const override { return "summarize"; }
        std::string description() const override { return "Summarise a URL or pasted text"; }
        std::string args_help() const override { return "/summarize <url-or-text>"; }

        agent::plugin::Skill descriptor() const override
        {
            auto s = Skill::descriptor();
            s.needs_text = true;
            s.needs_session_history = false;
            s.capabilities.emplace_back(
                "model", llm_ ? llm_->config().default_model : std::string{});
            s.capabilities.emplace_back(
                "url_fetch", fetcher_ ? "true" : "false");
            return s;
        }

        bool handle(const agent::plugin::DeliverEvent &d,
                    const ReplyChannel &out) override;

    private:
        SummarizeSkillConfig cfg_;
        std::shared_ptr<LlmClient> llm_;
        std::shared_ptr<UrlFetcher> fetcher_;
    };
} // namespace y_llm_bridge
