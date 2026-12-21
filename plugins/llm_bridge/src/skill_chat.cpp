// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillChat — see include/y_llm_bridge/skill_chat.h.
#include "y_llm_bridge/skill_chat.h"

#include <utility>

namespace y_llm_bridge
{
    SkillChat::SkillChat(ChatSkillConfig cfg,
                         std::shared_ptr<LlmClient> llm,
                         std::shared_ptr<ConversationStore> store)
        : cfg_(std::move(cfg)),
          llm_(std::move(llm)),
          store_(std::move(store)) {}

    bool SkillChat::handle(const agent::plugin::DeliverEvent &d,
                           const ReplyChannel &out)
    {
        agent::plugin::ReplyTextRequest reply = reply_for(d);

        const std::string prompt = deliver_text(d);
        if (prompt.empty())
        {
            // The peer typed "/chat" with no text. Polite usage hint
            // rather than a model call.
            reply.text = "Usage: /chat <message>";
            return out(reply);
        }
        if (!cfg_.enabled)
        {
            reply.text = "The /chat skill is disabled in this bridge's config.";
            return out(reply);
        }
        if (!llm_)
        {
            reply.text = kLlmClientMissing;
            return out(reply);
        }

        // Clip at 2*history_turns messages so the operator can dial history
        // below the store's hard cap without flushing it.
        ChatCompletionRequest req;
        req.max_tokens = cfg_.max_tokens;
        req.temperature = cfg_.temperature;

        req.messages.push_back({"system", cfg_.system_prompt});
        auto history = store_ ? store_->history(d.session_id)
                              : std::vector<ChatMessage>{};
        clip_paired_history(history, cfg_.history_turns);
        for (auto &m : history)
            req.messages.push_back(std::move(m));
        req.messages.push_back({"user", prompt});

        const ChatCompletionResult res = llm_->chat_completion(req);

        if (res.status != ChatCompletionStatus::Ok &&
            res.status != ChatCompletionStatus::Truncated)
        {
            reply.text = render_llm_error(res, kLlmUnreachableWithHint,
                                          kLlmTimeoutWithHint);
            return out(reply);
        }

        std::string text = res.content;
        if (res.status == ChatCompletionStatus::Truncated)
        {
            text.append(kTruncationSuffix);
        }
        reply.text = text;

        const bool sent = out(reply);

        // Append to history only after the daemon acknowledges the reply.
        // Without ReplyAck, committing the assistant turn would skew the next
        // conversation if the relay upload failed after our socket write.
        // Always commit the user turn though — the user definitely said it.
        if (store_)
        {
            store_->append(d.session_id, ChatMessage{"user", prompt});
            if (sent)
            {
                // Store the model's raw content (without the
                // "[output truncated]" suffix — that suffix is a peer-
                // facing affordance, not part of the assistant's turn).
                store_->append(d.session_id,
                               ChatMessage{"assistant", res.content});
            }
        }
        return sent;
    }

} // namespace y_llm_bridge
