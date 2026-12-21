// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillCodeReview — the `/code-review` skill.
//
// Wire shape: peer sends "/code-review <code>". Stateless. The model
// is asked to flag potential bugs, security issues, and unclear
// sections in plain text (no Markdown — the messenger renders plain
// text only).
#pragma once

#include "y_llm_bridge/config.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill.h"

#include <memory>
#include <string>

namespace y_llm_bridge
{
    class SkillCodeReview final : public Skill
    {
    public:
        SkillCodeReview(CodeReviewSkillConfig cfg,
                        std::shared_ptr<LlmClient> llm);

        std::string name() const override { return "code-review"; }
        std::string description() const override { return "Review code for bugs, security issues, and unclear sections"; }
        std::string args_help() const override { return "/code-review <code>"; }

        agent::plugin::Skill descriptor() const override
        {
            auto s = Skill::descriptor();
            s.needs_text = true;
            s.needs_session_history = false;
            s.capabilities.emplace_back(
                "model", llm_ ? llm_->config().default_model : std::string{});
            return s;
        }

        bool handle(const agent::plugin::DeliverEvent &d,
                    const ReplyChannel &out) override;

    private:
        CodeReviewSkillConfig cfg_;
        std::shared_ptr<LlmClient> llm_;
    };
} // namespace y_llm_bridge
