// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillChat — the `/chat` skill.
//
// Wire shape: peer sends "/chat <text>" or, once /chat has been used at
// least once on a session, plain text continues the conversation if the
// bridge is the session's primary plugin. SkillChat treats both cases
// the same way:
//   1. Pull the session's stored history (zero or more prior turns).
//   2. Build a chat-completions request:
//        [system_prompt] + [history] + [new user turn]
//   3. Call llm_client.chat_completion(); block until it returns.
//   4. Send one ReplyText with the assistant content (truncating with
//      "[output truncated]" when the model hit max_tokens).
//   5. Append both the user turn and the assistant turn to history so
//      the next turn carries full context.
//
// Error paths: the user sees a plain-text reply describing what went
// wrong ("model not running", "model busy", or the upstream error
// body). Better than silent failure — the peer is on a phone with no
// other channel to find out why the agent went quiet.
#pragma once

#include "y_llm_bridge/conversation_store.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill.h"

#include <memory>
#include <string>

namespace y_llm_bridge
{
    class SkillChat final : public Skill
    {
    public:
        // ConversationStore and LlmClient are injected so tests can swap
        // both for in-memory test doubles without subclassing this skill.
        // The skill does NOT own its dependencies — main() owns them and
        // outlives every Skill instance.
        SkillChat(ChatSkillConfig cfg,
                  std::shared_ptr<LlmClient> llm,
                  std::shared_ptr<ConversationStore> store);

        std::string name() const override { return "chat"; }
        std::string description() const override { return "Chat with a language model"; }
        std::string args_help() const override { return "/chat <message>"; }

        agent::plugin::Skill descriptor() const override
        {
            auto s = Skill::descriptor();
            s.needs_text = true;
            s.needs_session_history = true;
            // Surface the active model in the descriptor so a future
            // `/help chat` could read it back from the registry.
            s.capabilities.emplace_back("model",
                                        llm_ ? llm_->config().default_model
                                               : std::string{});
            return s;
        }

        bool handle(const agent::plugin::DeliverEvent &d,
                    const ReplyChannel &out) override;

    private:
        ChatSkillConfig cfg_;
        std::shared_ptr<LlmClient> llm_;
        std::shared_ptr<ConversationStore> store_;
    };
} // namespace y_llm_bridge
