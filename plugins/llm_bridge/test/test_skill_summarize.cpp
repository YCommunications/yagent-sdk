// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 10 — SkillSummarize tests.
//
// Coverage:
//   * Empty input → usage hint, no model call.
//   * Disabled → user-visible message, no model call.
//   * Inline text (short) → model receives "Inline text\n\n---\n<text>".
//   * URL path → fetcher invoked, HTML stripped, model receives text.
//   * Fetch failure (blocked/timeout/etc.) → user-friendly reply, no
//     model call.
//   * Truncation suffix appended on ChatCompletionStatus::Truncated.
#include <catch2/catch_test_macros.hpp>

#include "agent/plugin_proto.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill_summarize.h"
#include "y_llm_bridge/url_fetcher.h"

#include <memory>
#include <string>
#include <vector>

namespace plug = agent::plugin;
using y_llm_bridge::ChatCompletionRequest;
using y_llm_bridge::ChatCompletionResult;
using y_llm_bridge::ChatCompletionStatus;
using y_llm_bridge::FetchResult;
using y_llm_bridge::FetchStatus;
using y_llm_bridge::LlmClient;
using y_llm_bridge::LlmServerConfig;
using y_llm_bridge::SkillSummarize;
using y_llm_bridge::SummarizeSkillConfig;
using y_llm_bridge::UrlFetcher;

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

    class MockFetcher : public UrlFetcher
    {
    public:
        MockFetcher() : UrlFetcher(UrlFetcher::Config{}) {}
        FetchResult next_result;
        std::vector<std::string> urls_seen;
        FetchResult fetch(const std::string &url) override
        {
            urls_seen.push_back(url);
            return next_result;
        }
    };

    plug::DeliverEvent make_deliver(const std::string &args)
    {
        plug::DeliverEvent d;
        d.message_id = "mid";
        d.session_id = "sid";
        d.is_command = true;
        d.command_name = "summarize";
        d.command_args = args;
        // Match the daemon's contract: when /summarize was matched with
        // no args, the body forwarded to the plugin is also empty.
        d.text = args.empty() ? std::string{} : ("/summarize " + args);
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

    SummarizeSkillConfig small_cfg()
    {
        SummarizeSkillConfig c;
        c.system_prompt = "SUMM_SYS";
        c.max_tokens = 32;
        c.temperature = 0.2;
        c.inline_text_max_bytes = 2048;
        return c;
    }

} // namespace

TEST_CASE("skill_summarize: empty input prints usage", "[skill_summarize]")
{
    auto llm = std::make_shared<MockLlm>();
    auto fetcher = std::make_shared<MockFetcher>();
    SkillSummarize sk(small_cfg(), llm, fetcher);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver(""), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("Usage:") != std::string::npos);
    REQUIRE(llm->call_count == 0);
    REQUIRE(fetcher->urls_seen.empty());
}

TEST_CASE("skill_summarize: disabled flag blocks the call", "[skill_summarize]")
{
    auto llm = std::make_shared<MockLlm>();
    auto fetcher = std::make_shared<MockFetcher>();
    auto cfg = small_cfg();
    cfg.enabled = false;
    SkillSummarize sk(cfg, llm, fetcher);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("hello"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("disabled") != std::string::npos);
    REQUIRE(llm->call_count == 0);
}

TEST_CASE("skill_summarize: inline text path", "[skill_summarize]")
{
    auto llm = std::make_shared<MockLlm>();
    auto fetcher = std::make_shared<MockFetcher>();
    llm->next_result.status = ChatCompletionStatus::Ok;
    llm->next_result.content = "- bullet";
    SkillSummarize sk(small_cfg(), llm, fetcher);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("This is plain text to summarise."),
                      rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "- bullet");
    REQUIRE(llm->call_count == 1);
    REQUIRE(fetcher->urls_seen.empty());
    // Messages = [system, user]; user payload starts with the source label.
    REQUIRE(llm->requests[0].messages.size() == 2);
    REQUIRE(llm->requests[0].messages[0].role == "system");
    REQUIRE(llm->requests[0].messages[1].role == "user");
    REQUIRE(llm->requests[0].messages[1].content.rfind("Inline text", 0) == 0);
}

TEST_CASE("skill_summarize: URL path strips HTML", "[skill_summarize]")
{
    auto llm = std::make_shared<MockLlm>();
    auto fetcher = std::make_shared<MockFetcher>();
    fetcher->next_result.status = FetchStatus::Ok;
    fetcher->next_result.http_status = 200;
    fetcher->next_result.final_url = "https://example.com/article";
    fetcher->next_result.content_type = "text/html; charset=utf-8";
    fetcher->next_result.body =
        "<html><body><script>x</script><p>Hello world.</p></body></html>";
    llm->next_result.status = ChatCompletionStatus::Ok;
    llm->next_result.content = "summary text";

    SkillSummarize sk(small_cfg(), llm, fetcher);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("https://example.com/article"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "summary text");
    REQUIRE(fetcher->urls_seen.size() == 1);
    REQUIRE(fetcher->urls_seen[0] == "https://example.com/article");
    REQUIRE(llm->call_count == 1);
    const auto &user_msg = llm->requests[0].messages[1].content;
    REQUIRE(user_msg.find("Hello world.") != std::string::npos);
    REQUIRE(user_msg.find("<script>") == std::string::npos);
    REQUIRE(user_msg.find("URL: https://example.com/article") != std::string::npos);
}

TEST_CASE("skill_summarize: SSRF block surfaces a friendly message",
          "[skill_summarize]")
{
    auto llm = std::make_shared<MockLlm>();
    auto fetcher = std::make_shared<MockFetcher>();
    fetcher->next_result.status = FetchStatus::Blocked;
    fetcher->next_result.error_message = "loopback";

    SkillSummarize sk(small_cfg(), llm, fetcher);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("http://127.0.0.1/x"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("SSRF") != std::string::npos);
    REQUIRE(llm->call_count == 0);
}

TEST_CASE("skill_summarize: truncated reply gets suffix",
          "[skill_summarize]")
{
    auto llm = std::make_shared<MockLlm>();
    auto fetcher = std::make_shared<MockFetcher>();
    llm->next_result.status = ChatCompletionStatus::Truncated;
    llm->next_result.content = "partial";
    SkillSummarize sk(small_cfg(), llm, fetcher);
    ReplyCapture rc;
    REQUIRE(sk.handle(make_deliver("text to summarise"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("partial") != std::string::npos);
    REQUIRE(rc.seen[0].text.find("[output truncated]") != std::string::npos);
}
