// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillClear — the `/clear` skill: wipe this session's conversation
// history across every store the bridge owns.
//
// Why it lives here (not in the daemon): only the bridge knows which
// skills carry per-session state. /chat and /agent each have their
// own ConversationStore (so they don't cross-pollinate); /summarize,
// /translate, /code-review are stateless and have nothing to forget.
// /clear takes a list of stores and calls forget(session_id) on each.
//
// Wire shape:
//   peer sends "/clear" → bridge calls forget on every wired store →
//   reply "History cleared." (or a no-op message if there was no
//   history in the first place).
//
// The skill is intentionally trivial — no LLM call, no network, just
// store mutation. Cheap to run on every Deliver, so it does NOT bind
// the session as primary (peer typing plain text after /clear should
// continue to route to whatever primary the session already has, not
// to /clear itself).
#pragma once

#include "y_llm_bridge/conversation_store.h"
#include "y_llm_bridge/skill.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace y_llm_bridge
{
    class SkillClear final : public Skill
    {
    public:
        using StoreProvider = std::function<
            std::vector<std::shared_ptr<ConversationStore>>()>;

        // `stores` may be empty (the bridge then advertises /clear as a
        // friendly no-op — useful when only stateless skills are wired so
        // the peer doesn't get a "no such command" error).
        explicit SkillClear(std::vector<std::shared_ptr<ConversationStore>> stores);

        // Dynamic variant used by McpSkillManager: discovered MCP skills can add
        // stateful stores after /clear itself has been registered. Named factory
        // keeps `SkillClear({})` unambiguous for the static-vector constructor.
        static std::shared_ptr<SkillClear> with_store_provider(StoreProvider stores);

        std::string name() const override { return "clear"; }
        std::string description() const override
        {
            return "Forget this session's chat / agent conversation history";
        }
        std::string args_help() const override { return "/clear"; }

        bool handle(const agent::plugin::DeliverEvent &d,
                    const ReplyChannel &out) override;

    private:
        struct DynamicStoresTag
        {
        };
        SkillClear(StoreProvider stores, DynamicStoresTag);
        StoreProvider stores_;
    };

} // namespace y_llm_bridge
