// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 9 — SkillChat tests.
//
// SkillChat is tested against a mock LlmClient that records every
// ChatCompletionRequest it receives and returns a canned
// ChatCompletionResult. The store is a real ConversationStore — its
// own tests cover its internals; here we just need its external
// contract.
//
// Coverage:
//   * Happy path: /chat <text> → one ReplyText with model content;
//     history captures both turns.
//   * Multi-turn: second call includes prior history in the request,
//     and the history stays clipped at history_turns*2 messages.
//   * Truncation: ChatCompletionStatus::Truncated → reply appends
//     "[output truncated]"; history retains only the raw model content.
//   * Empty prompt: /chat with no args → usage hint, no model call.
//   * Disabled: cfg.enabled=false → user-visible message, no model call.
//   * Error mapping: ServerUnreachable / Timeout / HttpError all
//     produce non-empty user-friendly replies.
#include <catch2/catch_test_macros.hpp>

#include "agent/plugin_proto.h"
#include "y_llm_bridge/conversation_store.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill_chat.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace plug = agent::plugin;
using y_llm_bridge::ChatCompletionRequest;
using y_llm_bridge::ChatCompletionResult;
using y_llm_bridge::ChatCompletionStatus;
using y_llm_bridge::ChatMessage;
using y_llm_bridge::ChatSkillConfig;
using y_llm_bridge::ConversationStore;
using y_llm_bridge::LlmClient;
using y_llm_bridge::SkillChat;

namespace
{

    class MockLlm : public LlmClient
    {
    public:
        MockLlm() : LlmClient(y_llm_bridge::LlmServerConfig{}) {}

        // Set this before invoking the skill. The mock returns it verbatim.
        ChatCompletionResult next_result;
        // Captured copies of every request seen.
        std::vector<ChatCompletionRequest> requests;
        std::atomic<int> call_count{0};

        ChatCompletionResult chat_completion(
            const ChatCompletionRequest &req) override
        {
            requests.push_back(req);
            call_count.fetch_add(1);
            return next_result;
        }
    };

    plug::DeliverEvent make_deliver(const std::string &session_id,
                                    const std::string &command_name,
                                    const std::string &command_args,
                                    const std::string &text)
    {
        plug::DeliverEvent d;
        d.message_id = "msg-" + session_id + "-" + std::to_string(rand());
        d.session_id = session_id;
        d.is_command = !command_name.empty();
        d.command_name = command_name;
        d.command_args = command_args;
        d.text = text;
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

    ChatSkillConfig small_cfg()
    {
        ChatSkillConfig c;
        c.system_prompt = "TEST_SYSTEM";
        c.max_tokens = 64;
        c.temperature = 0.1;
        c.history_turns = 2; // 4 messages of history retained
        return c;
    }

} // namespace

TEST_CASE("skill_chat: happy path - one model call, one reply, history captured",
          "[skill_chat]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::Ok;
    llm->next_result.content = "Hello there!";
    llm->next_result.model_used = "gpt-oss-120b";
    llm->next_result.finish_reason = "stop";

    auto store = std::make_shared<ConversationStore>();
    SkillChat chat(small_cfg(), llm, store);

    ReplyCapture rc;
    const auto d = make_deliver("sid-1", "chat", "Tell me a joke", "/chat Tell me a joke");
    REQUIRE(chat.handle(d, rc.channel()));

    REQUIRE(llm->call_count.load() == 1);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "Hello there!");
    REQUIRE(rc.seen[0].session_id == "sid-1");
    REQUIRE(rc.seen[0].message_id == d.message_id);

    // The model request was system + user.
    const auto &req = llm->requests[0];
    REQUIRE(req.messages.size() == 2);
    REQUIRE(req.messages[0].role == "system");
    REQUIRE(req.messages[0].content == "TEST_SYSTEM");
    REQUIRE(req.messages[1].role == "user");
    REQUIRE(req.messages[1].content == "Tell me a joke");
    REQUIRE(req.max_tokens == 64);

    // History has the user turn and the assistant turn.
    auto h = store->history("sid-1");
    REQUIRE(h.size() == 2);
    REQUIRE(h[0].role == "user");
    REQUIRE(h[0].content == "Tell me a joke");
    REQUIRE(h[1].role == "assistant");
    REQUIRE(h[1].content == "Hello there!");
}

TEST_CASE("skill_chat: multi-turn - prior history is included in the next request",
          "[skill_chat][history]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::Ok;
    llm->next_result.content = "Answer 1";
    auto store = std::make_shared<ConversationStore>();
    SkillChat chat(small_cfg(), llm, store);

    ReplyCapture rc;
    REQUIRE(chat.handle(make_deliver("sid-1", "chat", "First Q", ""), rc.channel()));

    llm->next_result.content = "Answer 2";
    REQUIRE(chat.handle(make_deliver("sid-1", "chat", "Second Q", ""), rc.channel()));

    REQUIRE(llm->call_count.load() == 2);
    const auto &req2 = llm->requests[1];
    // system + 2 history (user/assistant) + new user = 4 messages.
    REQUIRE(req2.messages.size() == 4);
    REQUIRE(req2.messages[0].role == "system");
    REQUIRE(req2.messages[1].role == "user");
    REQUIRE(req2.messages[1].content == "First Q");
    REQUIRE(req2.messages[2].role == "assistant");
    REQUIRE(req2.messages[2].content == "Answer 1");
    REQUIRE(req2.messages[3].role == "user");
    REQUIRE(req2.messages[3].content == "Second Q");

    // Replies came through.
    REQUIRE(rc.seen.size() == 2);
    REQUIRE(rc.seen[1].text == "Answer 2");
}

TEST_CASE("skill_chat: history clipped at history_turns*2", "[skill_chat][history]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::Ok;
    auto store = std::make_shared<ConversationStore>();

    ChatSkillConfig cfg = small_cfg();
    cfg.history_turns = 1; // 2 messages of history retained
    SkillChat chat(cfg, llm, store);

    ReplyCapture rc;
    // Three turns — by turn 3, the request should carry only the
    // 2-message clip of history (T2 user/assistant), not T1.
    llm->next_result.content = "A1";
    REQUIRE(chat.handle(make_deliver("sid", "chat", "Q1", ""), rc.channel()));
    llm->next_result.content = "A2";
    REQUIRE(chat.handle(make_deliver("sid", "chat", "Q2", ""), rc.channel()));
    llm->next_result.content = "A3";
    REQUIRE(chat.handle(make_deliver("sid", "chat", "Q3", ""), rc.channel()));

    REQUIRE(llm->call_count.load() == 3);
    const auto &req3 = llm->requests[2];
    // system + 2 history + new user = 4 messages.
    REQUIRE(req3.messages.size() == 4);
    REQUIRE(req3.messages[1].content == "Q2");
    REQUIRE(req3.messages[2].content == "A2");
    REQUIRE(req3.messages[3].content == "Q3");
}

TEST_CASE("skill_chat: Truncated status appends [output truncated] to reply",
          "[skill_chat][truncate]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::Truncated;
    llm->next_result.content = "partial-output";
    llm->next_result.finish_reason = "length";
    auto store = std::make_shared<ConversationStore>();
    SkillChat chat(small_cfg(), llm, store);

    ReplyCapture rc;
    REQUIRE(chat.handle(make_deliver("sid", "chat", "Q", ""), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("partial-output") != std::string::npos);
    REQUIRE(rc.seen[0].text.find("[output truncated]") != std::string::npos);

    // History should hold the raw model content WITHOUT the truncation
    // marker — the marker is a peer affordance, not the assistant's turn.
    auto h = store->history("sid");
    REQUIRE(h.size() == 2);
    REQUIRE(h[1].content == "partial-output");
}

TEST_CASE("skill_chat: empty prompt yields a usage hint, no model call",
          "[skill_chat][empty]")
{
    auto llm = std::make_shared<MockLlm>();
    auto store = std::make_shared<ConversationStore>();
    SkillChat chat(small_cfg(), llm, store);

    ReplyCapture rc;
    REQUIRE(chat.handle(make_deliver("sid", "chat", "", ""), rc.channel()));
    REQUIRE(llm->call_count.load() == 0);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("Usage:") != std::string::npos);
}

TEST_CASE("skill_chat: disabled config short-circuits with a user message",
          "[skill_chat][disabled]")
{
    auto llm = std::make_shared<MockLlm>();
    auto store = std::make_shared<ConversationStore>();
    ChatSkillConfig cfg = small_cfg();
    cfg.enabled = false;
    SkillChat chat(cfg, llm, store);

    ReplyCapture rc;
    REQUIRE(chat.handle(make_deliver("sid", "chat", "anything", ""), rc.channel()));
    REQUIRE(llm->call_count.load() == 0);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("disabled") != std::string::npos);
}

TEST_CASE("skill_chat: ServerUnreachable -> user-friendly 'not reachable' reply",
          "[skill_chat][error]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::ServerUnreachable;
    llm->next_result.error_message = "Connection refused";
    auto store = std::make_shared<ConversationStore>();
    SkillChat chat(small_cfg(), llm, store);

    ReplyCapture rc;
    REQUIRE(chat.handle(make_deliver("sid", "chat", "Q", ""), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("reachable") != std::string::npos);
    // History should NOT capture the assistant turn on error — but the
    // user turn IS captured (they did say it).
    auto h = store->history("sid");
    REQUIRE(h.size() == 0); // because the error path returns early
}

TEST_CASE("skill_chat: Timeout -> 'too long to respond' reply",
          "[skill_chat][error]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::Timeout;
    auto store = std::make_shared<ConversationStore>();
    SkillChat chat(small_cfg(), llm, store);

    ReplyCapture rc;
    REQUIRE(chat.handle(make_deliver("sid", "chat", "Q", ""), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("too long") != std::string::npos);
}

TEST_CASE("skill_chat: ServerBusy -> 'busy, try again' reply (NOT 'not reachable')",
          "[skill_chat][error][busy]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::ServerBusy;
    auto store = std::make_shared<ConversationStore>();
    SkillChat chat(small_cfg(), llm, store);

    ReplyCapture rc;
    REQUIRE(chat.handle(make_deliver("sid", "chat", "Q", ""), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    // ServerBusy must NOT render as "not reachable" — that's the
    // misleading message H1 fixes.
    REQUIRE(rc.seen[0].text.find("reachable") == std::string::npos);
    REQUIRE(rc.seen[0].text.find("busy") != std::string::npos);
    // No assistant turn captured on error path.
    REQUIRE(store->history("sid").empty());
}

TEST_CASE("skill_chat: HttpError forwards upstream error_message",
          "[skill_chat][error]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::HttpError;
    llm->next_result.http_status = 400;
    llm->next_result.error_message = "context window exceeded";
    auto store = std::make_shared<ConversationStore>();
    SkillChat chat(small_cfg(), llm, store);

    ReplyCapture rc;
    REQUIRE(chat.handle(make_deliver("sid", "chat", "Q", ""), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("400") != std::string::npos);
    REQUIRE(rc.seen[0].text.find("context window exceeded") != std::string::npos);
}
