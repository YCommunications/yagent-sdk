// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillTranslate — the `/translate` skill.
//
// Wire shape: peer sends "/translate <target-lang> <text>". The first
// whitespace-separated token is treated as the target language (e.g.
// "es", "spanish", "fr", "japanese"); the rest is the text to
// translate. Stateless — no conversation history.
#pragma once

#include "y_llm_bridge/config.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill.h"

#include <memory>
#include <string>

namespace y_llm_bridge
{
    class SkillTranslate final : public Skill
    {
    public:
        SkillTranslate(TranslateSkillConfig cfg, std::shared_ptr<LlmClient> llm);

        std::string name() const override { return "translate"; }
        std::string description() const override { return "Translate text into the requested language"; }
        std::string args_help() const override { return "/translate <target-language> <text>"; }

        agent::plugin::Skill descriptor() const override
        {
            auto s = Skill::descriptor();
            s.needs_text = true;
            s.needs_session_history = false;
            s.capabilities.emplace_back(
                "model", llm_ ? llm_->config().default_model : std::string{});
            return s;
        }

        bool handle(const agent::plugin::DeliverEvent &d, const ReplyChannel &out) override;

    private:
        // Split "es Hello world" into {"es", "Hello world"}. Returns
        // false if the input doesn't contain at least a target language
        // and one non-empty word of payload.
        static bool split_target_and_text(const std::string &input,
                                          std::string &target_lang,
                                          std::string &text);

        TranslateSkillConfig cfg_;
        std::shared_ptr<LlmClient> llm_;
    };
} // namespace y_llm_bridge
