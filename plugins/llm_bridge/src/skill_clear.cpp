// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillClear — see include/y_llm_bridge/skill_clear.h.
#include "y_llm_bridge/skill_clear.h"

#include <utility>

namespace y_llm_bridge
{
    SkillClear::SkillClear(std::vector<std::shared_ptr<ConversationStore>> stores)
        : stores_([stores = std::move(stores)]
                  { return stores; }) {}

    SkillClear::SkillClear(StoreProvider stores, DynamicStoresTag)
        : stores_(std::move(stores)) {}

    std::shared_ptr<SkillClear>
    SkillClear::with_store_provider(StoreProvider stores)
    {
        return std::shared_ptr<SkillClear>(
            new SkillClear(std::move(stores), DynamicStoresTag{}));
    }

    bool SkillClear::handle(const agent::plugin::DeliverEvent &d,
                            const ReplyChannel &out)
    {
        agent::plugin::ReplyTextRequest reply;
        reply.message_id = d.message_id;
        reply.session_id = d.session_id;

        // No stores wired = nothing to forget. Tell the peer rather than
        // silently succeeding so the operator can spot a misconfiguration.
        const auto stores = stores_ ? stores_()
                                    : std::vector<std::shared_ptr<ConversationStore>>{};
        if (stores.empty())
        {
            reply.text = "Nothing to clear — this bridge has no stateful "
                         "skills wired.";
            return out(reply);
        }

        // Iterate every store and ask it to forget THIS session. forget()
        // is a no-op when the session isn't in the store, so calling it on
        // both /chat's and /agent's stores costs nothing when only one
        // skill was used.
        for (const auto &s : stores)
        {
            if (s)
                s->forget(d.session_id);
        }

        reply.text = "History cleared. Next message starts a fresh "
                     "conversation.";
        return out(reply);
    }

} // namespace y_llm_bridge
