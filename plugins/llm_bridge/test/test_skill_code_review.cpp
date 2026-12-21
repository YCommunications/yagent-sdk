// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 10 — SkillCodeReview tests.
#include <catch2/catch_test_macros.hpp>

#include "agent/plugin_proto.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill_code_review.h"

#include <memory>
#include <string>
#include <vector>

namespace plug = agent::plugin;
using y_llm_bridge::ChatCompletionRequest;
using y_llm_bridge::ChatCompletionResult;
using y_llm_bridge::ChatCompletionStatus;
using y_llm_bridge::CodeReviewSkillConfig;
using y_llm_bridge::LlmClient;
using y_llm_bridge::LlmServerConfig;
using y_llm_bridge::SkillCodeReview;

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
        d.command_name = "code-review";
        d.command_args = args;
        d.text = args.empty() ? std::string{} : ("/code-review " + args);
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

TEST_CASE("skill_code_review: empty input prints usage", "[skill_code_review]")
{
    auto llm = std::make_shared<MockLlm>();
    SkillCodeReview sk(CodeReviewSkillConfig{}, llm);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver(""), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("Usage:") != std::string::npos);
    REQUIRE(llm->call_count == 0);
}

TEST_CASE("skill_code_review: forwards code verbatim to the model",
          "[skill_code_review]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::Ok;
    llm->next_result.content = "[bug] off-by-one on line 3";
    SkillCodeReview sk(CodeReviewSkillConfig{}, llm);
    ReplyCapture rc;
    const std::string code = "for (int i = 0; i <= n; ++i) { v[i] = 0; }";
    REQUIRE(sk.handle(make_deliver(code), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "[bug] off-by-one on line 3");
    REQUIRE(llm->call_count == 1);
    REQUIRE(llm->requests[0].messages.size() == 2);
    REQUIRE(llm->requests[0].messages[1].role == "user");
    REQUIRE(llm->requests[0].messages[1].content == code);
}

TEST_CASE("skill_code_review: truncated reply gets suffix",
          "[skill_code_review]")
{
    auto llm = std::make_shared<MockLlm>();
    llm->next_result.status = ChatCompletionStatus::Truncated;
    llm->next_result.content = "[bug] first issue ...";
    SkillCodeReview sk(CodeReviewSkillConfig{}, llm);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("void f(){}"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("[output truncated]") != std::string::npos);
}

TEST_CASE("skill_code_review: disabled flag blocks the call",
          "[skill_code_review]")
{
    auto llm = std::make_shared<MockLlm>();
    CodeReviewSkillConfig cfg;
    cfg.enabled = false;
    SkillCodeReview sk(cfg, llm);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("void f(){}"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("disabled") != std::string::npos);
    REQUIRE(llm->call_count == 0);
}
