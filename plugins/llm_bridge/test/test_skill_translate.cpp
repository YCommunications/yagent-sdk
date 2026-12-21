// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 10 — SkillTranslate tests.
#include <catch2/catch_test_macros.hpp>

#include "agent/plugin_proto.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill_translate.h"

#include <memory>
#include <string>
#include <vector>

namespace plug = agent::plugin;
using y_llm_bridge::ChatCompletionRequest;
using y_llm_bridge::ChatCompletionResult;
using y_llm_bridge::ChatCompletionStatus;
using y_llm_bridge::LlmClient;
using y_llm_bridge::LlmServerConfig;
using y_llm_bridge::SkillTranslate;
using y_llm_bridge::TranslateSkillConfig;

namespace
{

    class MockLlm : public LlmClient
    {
    public:
        MockLlm() : LlmClient(LlmServerConfig{}) {}
        ChatCompletionResult next_result;
        std::vector<ChatCompletionRequest> requests;
        int call_count = 0;
        ChatCompletionResult chat_completion(const ChatCompletionRequest &req) override
        {
            requests.push_back(req);
            ++call_count;
            return next_result;
        }
    };

    plug::DeliverEvent make_deliver(const std::string &args)
    {
        plug::DeliverEvent d;
        d.message_id = "mid";
        d.session_id = "sid";
        d.is_command = true;
        d.command_name = "translate";
        d.command_args = args;
        d.text = args.empty() ? std::string{} : ("/translate " + args);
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

TEST_CASE("skill_translate: empty input prints usage", "[skill_translate]")
{
    auto llm = std::make_shared<MockLlm>();
    SkillTranslate sk(TranslateSkillConfig{}, llm);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver(""), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("Usage:") != std::string::npos);
    REQUIRE(llm->call_count == 0);
}

TEST_CASE("skill_translate: missing text prints usage hint",
          "[skill_translate]")
{
    auto llm = std::make_shared<MockLlm>();
    SkillTranslate sk(TranslateSkillConfig{}, llm);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("es"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("Usage:") != std::string::npos);
    REQUIRE(llm->call_count == 0);
}

TEST_CASE("skill_translate: routes target language to the system+user payload",
          "[skill_translate]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::Ok;
    llm->next_result.content = "Hola, ¿cómo estás?";
    SkillTranslate sk(TranslateSkillConfig{}, llm);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("es Hello, how are you?"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "Hola, ¿cómo estás?");
    REQUIRE(llm->call_count == 1);
    REQUIRE(llm->requests[0].messages.size() == 2);
    REQUIRE(llm->requests[0].messages[0].role == "system");
    // User payload starts with the language tag.
    REQUIRE(llm->requests[0].messages[1].role == "user");
    REQUIRE(llm->requests[0].messages[1].content.rfind("Target language: es", 0) == 0);
    REQUIRE(llm->requests[0].messages[1].content.find("Hello, how are you?") != std::string::npos);
}

TEST_CASE("skill_translate: disabled flag blocks the call",
          "[skill_translate]")
{
    auto llm = std::make_shared<MockLlm>();
    TranslateSkillConfig cfg;
    cfg.enabled = false;
    SkillTranslate sk(cfg, llm);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("es hello"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("disabled") != std::string::npos);
    REQUIRE(llm->call_count == 0);
}
