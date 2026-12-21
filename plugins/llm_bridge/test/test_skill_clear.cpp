// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 11 — SkillClear tests.
//
// Coverage:
//   * Happy path: with two stores wired, /clear forgets the session
//     in BOTH. (Mirrors the production wiring: chat_store + agent_store.)
//   * Non-session sessions stay put — /clear is per-session.
//   * Empty store list: skill replies with a "nothing to clear" hint
//     instead of pretending it worked.
#include <catch2/catch_test_macros.hpp>

#include "agent/plugin_proto.h"
#include "y_llm_bridge/conversation_store.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill_clear.h"

#include <memory>
#include <string>
#include <vector>

namespace plug = agent::plugin;
using y_llm_bridge::ChatMessage;
using y_llm_bridge::ConversationStore;
using y_llm_bridge::SkillClear;

namespace
{

    plug::DeliverEvent make_clear(const std::string &session_id)
    {
        plug::DeliverEvent d;
        d.message_id = "msg-clear-" + session_id;
        d.session_id = session_id;
        d.is_command = true;
        d.command_name = "clear";
        d.command_args = "";
        d.text = "/clear";
        return d;
    }

    struct ReplyCapture
    {
        std::vector<plug::ReplyTextRequest> seen;
        y_llm_bridge::ReplyChannel channel()
        {
            return [this](const plug::ReplyTextRequest &r)
            {
                seen.push_back(r);
                return true;
            };
        }
    };

} // namespace

TEST_CASE("skill_clear: forgets the session in every wired store",
          "[skill_clear]")
{
    auto store_a = std::make_shared<ConversationStore>();
    auto store_b = std::make_shared<ConversationStore>();
    store_a->append("sid-1", ChatMessage{"user", "hi"});
    store_a->append("sid-1", ChatMessage{"assistant", "hello"});
    store_b->append("sid-1", ChatMessage{"user", "agent query"});
    store_b->append("sid-1", ChatMessage{"assistant", "agent reply"});
    REQUIRE(store_a->history("sid-1").size() == 2);
    REQUIRE(store_b->history("sid-1").size() == 2);

    SkillClear clear({store_a, store_b});

    ReplyCapture rc;
    REQUIRE(clear.handle(make_clear("sid-1"), rc.channel()));

    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("cleared") != std::string::npos);
    REQUIRE(store_a->history("sid-1").empty());
    REQUIRE(store_b->history("sid-1").empty());
}

TEST_CASE("skill_clear: only the targeted session is forgotten",
          "[skill_clear][isolation]")
{
    auto store = std::make_shared<ConversationStore>();
    store->append("sid-1", ChatMessage{"user", "for one"});
    store->append("sid-1", ChatMessage{"assistant", "reply one"});
    store->append("sid-2", ChatMessage{"user", "for two"});
    store->append("sid-2", ChatMessage{"assistant", "reply two"});
    REQUIRE(store->history("sid-1").size() == 2);
    REQUIRE(store->history("sid-2").size() == 2);

    SkillClear clear({store});

    ReplyCapture rc;
    REQUIRE(clear.handle(make_clear("sid-1"), rc.channel()));

    REQUIRE(store->history("sid-1").empty());
    // sid-2 must be untouched.
    REQUIRE(store->history("sid-2").size() == 2);
}

TEST_CASE("skill_clear: no stores wired -> friendly no-op message",
          "[skill_clear][empty]")
{
    SkillClear clear({});
    ReplyCapture rc;
    REQUIRE(clear.handle(make_clear("sid"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("Nothing to clear") != std::string::npos);
}

TEST_CASE("skill_clear: forget() on a session that never had history is OK",
          "[skill_clear][idempotent]")
{
    auto store = std::make_shared<ConversationStore>();
    SkillClear clear({store});
    ReplyCapture rc;
    REQUIRE(clear.handle(make_clear("unknown-sid"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("cleared") != std::string::npos);
}

TEST_CASE("skill_clear: dynamic provider includes stores discovered later",
          "[skill_clear][dynamic]")
{
    std::vector<std::shared_ptr<ConversationStore>> stores;
    auto clear = SkillClear::with_store_provider([&stores]
                                                 { return stores; });

    auto discovered = std::make_shared<ConversationStore>();
    discovered->append("sid", ChatMessage{"user", "remember me"});
    stores.push_back(discovered);

    ReplyCapture rc;
    REQUIRE(clear->handle(make_clear("sid"), rc.channel()));
    CHECK(discovered->history("sid").empty());
    REQUIRE(rc.seen.size() == 1);
    CHECK(rc.seen[0].text.find("cleared") != std::string::npos);
}
