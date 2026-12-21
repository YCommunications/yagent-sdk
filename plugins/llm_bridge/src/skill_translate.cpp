// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillTranslate — see include/y_llm_bridge/skill_translate.h.
#include "y_llm_bridge/skill_translate.h"

#include <cctype>
#include <utility>

namespace y_llm_bridge
{
    SkillTranslate::SkillTranslate(TranslateSkillConfig cfg,
                                   std::shared_ptr<LlmClient> llm)
        : cfg_(std::move(cfg)), llm_(std::move(llm)) {}

    bool SkillTranslate::split_target_and_text(const std::string &input,
                                               std::string &target_lang,
                                               std::string &text)
    {
        const std::size_t ws =
            input.find_first_of(" \t\r\n");
        if (ws == std::string::npos)
            return false;
        target_lang = input.substr(0, ws);
        // Skip the run of whitespace.
        std::size_t i = ws;
        while (i < input.size() &&
               std::isspace(static_cast<unsigned char>(input[i])))
            ++i;
        text = trim_ascii(input.substr(i));
        return !target_lang.empty() && !text.empty();
    }

    bool SkillTranslate::handle(const agent::plugin::DeliverEvent &d,
                                const ReplyChannel &out)
    {
        agent::plugin::ReplyTextRequest reply = reply_for(d);

        const std::string input = deliver_text(d);
        if (input.empty())
        {
            reply.text = "Usage: /translate <target-language> <text>";
            return out(reply);
        }
        if (!cfg_.enabled)
        {
            reply.text = "The /translate skill is disabled in this bridge's config.";
            return out(reply);
        }
        if (!llm_)
        {
            reply.text = kLlmClientMissing;
            return out(reply);
        }

        std::string target_lang;
        std::string text;
        if (!split_target_and_text(input, target_lang, text))
        {
            reply.text =
                "Usage: /translate <target-language> <text>\n"
                "Example: /translate es Hello, how are you?";
            return out(reply);
        }

        ChatCompletionRequest req;
        req.max_tokens = cfg_.max_tokens;
        req.temperature = cfg_.temperature;
        req.messages.push_back({"system", cfg_.system_prompt});
        req.messages.push_back(
            {"user", "Target language: " + target_lang + "\n\n" + text});

        const ChatCompletionResult res = llm_->chat_completion(req);
        return reply_llm_result(out, reply, res, kLlmUnreachableShort,
                                kLlmTimeoutShort);
    }
} // namespace y_llm_bridge
