// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillCodeReview — see include/y_llm_bridge/skill_code_review.h.
#include "y_llm_bridge/skill_code_review.h"

#include <utility>

namespace y_llm_bridge
{
    SkillCodeReview::SkillCodeReview(CodeReviewSkillConfig cfg,
                                     std::shared_ptr<LlmClient> llm)
        : cfg_(std::move(cfg)), llm_(std::move(llm)) {}

    bool SkillCodeReview::handle(const agent::plugin::DeliverEvent &d,
                                 const ReplyChannel &out)
    {
        agent::plugin::ReplyTextRequest reply = reply_for(d);

        const std::string code = deliver_text(d);
        if (code.empty())
        {
            reply.text = "Usage: /code-review <code>";
            return out(reply);
        }
        if (!cfg_.enabled)
        {
            reply.text = "The /code-review skill is disabled in this bridge's config.";
            return out(reply);
        }
        if (!llm_)
        {
            reply.text = kLlmClientMissing;
            return out(reply);
        }

        ChatCompletionRequest req;
        req.max_tokens = cfg_.max_tokens;
        req.temperature = cfg_.temperature;
        req.messages.push_back({"system", cfg_.system_prompt});
        req.messages.push_back({"user", code});

        const ChatCompletionResult res = llm_->chat_completion(req);
        return reply_llm_result(out, reply, res, kLlmUnreachableShort,
                                kLlmTimeoutShort);
    }

} // namespace y_llm_bridge
