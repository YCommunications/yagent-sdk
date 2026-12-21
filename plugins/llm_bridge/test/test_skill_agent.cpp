// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 11 — SkillAgent tests.
//
// Same pattern as test_skill_chat: a MockLlm subclass returns a
// scripted sequence of ChatCompletionResults; the test asserts the
// agent loop executes tools, threads results back into the next
// request, and finally emits one ReplyText with the model's final
// content. A FakeTool records every invocation so we can also assert
// that the agent passed the right arguments.
//
// Coverage:
//   * Direct answer (no tool calls) → single LLM call, single reply.
//   * One tool round → two LLM calls, one FakeTool invocation, reply
//     is the second LLM call's content.
//   * Two tool rounds → three LLM calls.
//   * Unknown tool name → tool message says "no tool named X is
//     configured", model still gets a chance to recover.
//   * max_iterations cap → the last LLM call is forced with
//     tool_choice="none", and the final reply does NOT echo raw
//     tool_call JSON to the user.
//   * History persistence: only user + final assistant turn survive in
//     ConversationStore (no tool-call cruft).
//   * Embedded <tool_call> in content (fallback path) — round-trips
//     through LlmClient's parser and SkillAgent treats it the same
//     as structured tool_calls.
#include <catch2/catch_test_macros.hpp>

#include "agent/plugin_proto.h"
#include "y_llm_bridge/agent_tool.h"
#include "y_llm_bridge/alert_sessions_tool.h"
#include "y_llm_bridge/conversation_store.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/net_alert_pump.h"
#include "y_llm_bridge/skill_agent.h"
#include "y_llm_bridge/vault_tool.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <vector>

namespace plug = agent::plugin;
using y_llm_bridge::AgentSkillConfig;
using y_llm_bridge::AgentTool;
using y_llm_bridge::ChatCompletionRequest;
using y_llm_bridge::ChatCompletionResult;
using y_llm_bridge::ChatCompletionStatus;
using y_llm_bridge::ChatMessage;
using y_llm_bridge::ConversationStore;
using y_llm_bridge::LlmClient;
using y_llm_bridge::SkillAgent;
using y_llm_bridge::ToolCall;
using y_llm_bridge::ToolResult;

namespace
{

    class ScriptedLlm : public LlmClient
    {
    public:
        ScriptedLlm() : LlmClient(y_llm_bridge::LlmServerConfig{}) {}

        // Push results in the order chat_completion will pop them. If the
        // queue is empty when a call comes in, the test fails fast (better
        // than returning Internal silently).
        std::deque<ChatCompletionResult> script;
        std::vector<ChatCompletionRequest> requests;
        std::mutex mu;

        ChatCompletionResult chat_completion(
            const ChatCompletionRequest &req) override
        {
            std::lock_guard<std::mutex> lk(mu);
            requests.push_back(req);
            if (script.empty())
            {
                ChatCompletionResult r;
                r.status = ChatCompletionStatus::Internal;
                r.error_message = "ScriptedLlm: out of scripted responses";
                return r;
            }
            auto r = std::move(script.front());
            script.pop_front();
            return r;
        }
    };

    class FakeTool : public AgentTool
    {
    public:
        FakeTool(std::string n, std::string desc, std::string schema,
                 std::string canned_response, bool ok = true)
            : name_(std::move(n)),
              desc_(std::move(desc)),
              schema_(std::move(schema)),
              canned_(std::move(canned_response)),
              ok_(ok) {}

        std::string name() const override { return name_; }
        std::string description() const override { return desc_; }
        std::string parameters_schema_json() const override { return schema_; }

        ToolResult invoke(const std::string &arguments_json) override
        {
            std::lock_guard<std::mutex> lk(mu_);
            seen_args_.push_back(arguments_json);
            invocations_.fetch_add(1);
            ToolResult r;
            r.ok = ok_;
            if (ok_)
                r.content = canned_;
            else
                r.error_message = canned_;
            return r;
        }

        int invocations() const { return invocations_.load(); }
        std::vector<std::string> seen_args() const
        {
            std::lock_guard<std::mutex> lk(mu_);
            return seen_args_;
        }

    private:
        std::string name_, desc_, schema_, canned_;
        bool ok_;
        std::atomic<int> invocations_{0};
        mutable std::mutex mu_;
        std::vector<std::string> seen_args_;
    };

    plug::DeliverEvent make_deliver(const std::string &session_id,
                                    const std::string &command_args,
                                    const std::string &text = "")
    {
        plug::DeliverEvent d;
        d.message_id = "msg-" + session_id;
        d.session_id = session_id;
        d.is_command = true;
        d.command_name = "agent";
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

    AgentSkillConfig small_cfg()
    {
        AgentSkillConfig c;
        c.system_prompt = "TEST_AGENT_SYS";
        c.max_tokens = 64;
        c.temperature = 0.1;
        c.history_turns = 2;
        c.max_iterations = 4;
        c.max_tool_result_chars = 1024;
        // Pin the retry nudge so tests assert against a stable fragment
        // ("TEST_RETRY_NUDGE") regardless of how the default in
        // AgentSkillConfig drifts as the analyst persona evolves. The
        // production default is exercised separately via the example
        // prompts.json — this just isolates the recovery-loop test.
        c.empty_retry_nudge = "TEST_RETRY_NUDGE: please try again now.";
        return c;
    }

    ChatCompletionResult ok_text(const std::string &s)
    {
        ChatCompletionResult r;
        r.status = ChatCompletionStatus::Ok;
        r.content = s;
        r.finish_reason = "stop";
        return r;
    }

    ChatCompletionResult tool_call(const std::string &id,
                                   const std::string &name,
                                   const std::string &args_json,
                                   const std::string &assistant_content = "")
    {
        ChatCompletionResult r;
        r.status = ChatCompletionStatus::Ok;
        r.content = assistant_content;
        r.finish_reason = "tool_calls";
        ToolCall tc;
        tc.id = id;
        tc.name = name;
        tc.arguments_json = args_json;
        r.tool_calls.push_back(tc);
        return r;
    }

} // namespace

TEST_CASE("skill_agent: direct answer - no tool calls, single LLM round",
          "[skill_agent]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text("Direct answer."));

    auto store = std::make_shared<ConversationStore>();
    std::vector<std::shared_ptr<AgentTool>> tools;
    tools.push_back(std::make_shared<FakeTool>(
        "web_search", "x", "{}", "unused"));

    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "What is 2+2?"), rc.channel()));

    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "Direct answer.");
    REQUIRE(llm->requests.size() == 1);

    // History should contain exactly user + final assistant.
    auto h = store->history("sid");
    REQUIRE(h.size() == 2);
    REQUIRE(h[0].role == "user");
    REQUIRE(h[0].content == "What is 2+2?");
    REQUIRE(h[1].role == "assistant");
    REQUIRE(h[1].content == "Direct answer.");
}

TEST_CASE("skill_agent: approval markers are rewritten to fresh bridge tokens",
          "[skill_agent][approve][token]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text(
        "Approve this watch.\n"
        "[[approve:A1B2C3:Watch BTC for a $100 move, 24h]]\n"
        "[[watch:A1B2C3:{\"symbol\":\"BTC\","
        "\"condition\":{\"kind\":\"price_delta\","
        "\"magnitude\":100},"
        "\"expires_in_hours\":24}]]"));

    auto vault_watch = std::make_shared<FakeTool>(
        "vault_watch",
        "Register a Vault-side alert.",
        R"({"type":"object"})",
        R"({"watch_id":"watch123"})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_watch};

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture first;
    REQUIRE(agent.handle(make_deliver("sid", "watch BTC for a $100 move"),
                         first.channel()));
    REQUIRE(first.seen.size() == 1);

    const std::string &reply_text = first.seen[0].text;
    REQUIRE(reply_text.find("A1B2C3") == std::string::npos);

    std::smatch approve_match;
    std::smatch watch_match;
    const std::regex approve_re(R"(\[\[approve:([A-Za-z0-9_-]+):)");
    const std::regex watch_re(R"(\[\[watch:([A-Za-z0-9_-]+):)");
    REQUIRE(std::regex_search(reply_text, approve_match, approve_re));
    REQUIRE(std::regex_search(reply_text, watch_match, watch_re));

    const std::string token = approve_match[1].str();
    REQUIRE(token != "A1B2C3");
    REQUIRE(token.size() == 12);
    REQUIRE(watch_match[1].str() == token);

    auto history = store->history("sid");
    REQUIRE(history.size() == 2);
    REQUIRE(history[1].role == "assistant");
    REQUIRE(history[1].content.find("A1B2C3") == std::string::npos);
    REQUIRE(history[1].content.find("[[watch:" + token + ":") != std::string::npos);

    ReplyCapture second;
    REQUIRE(agent.handle(make_deliver("sid", "/approve " + token),
                         second.channel()));
    REQUIRE(llm->requests.size() == 1);
    REQUIRE(vault_watch->invocations() == 1);
    REQUIRE_FALSE(vault_watch->seen_args().empty());
    const std::string seen_args = vault_watch->seen_args().back();
    REQUIRE(seen_args.find("\"confirm_token\":\"" + token + "\"") != std::string::npos);
    REQUIRE(seen_args.find("A1B2C3") == std::string::npos);
}

TEST_CASE("skill_agent: approval reply carries a ~1-hour wire expiry",
          "[skill_agent][approve][expiry]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text(
        "Approve this watch.\n"
        "[[approve:TOK123:Watch BTC, 24h]]\n"
        "[[watch:TOK123:{\"symbol\":\"BTC\"}]]"));

    auto store = std::make_shared<ConversationStore>();
    std::vector<std::shared_ptr<AgentTool>> tools = {
        std::make_shared<FakeTool>("vault_watch", "x", R"({"type":"object"})",
                                   R"({"watch_id":"w1"})")};
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    const std::uint64_t before = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "watch BTC"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    // One hour out, with a few seconds of slop for a slow scheduler.
    REQUIRE(rc.seen[0].expires_at >= before + 3600);
    REQUIRE(rc.seen[0].expires_at <= before + 3600 + 5);
}

TEST_CASE("skill_agent: a plain (non-approval) reply has no wire expiry",
          "[skill_agent][approve][expiry]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text("Just an answer, no approval."));

    auto store = std::make_shared<ConversationStore>();
    std::vector<std::shared_ptr<AgentTool>> tools;
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "hi"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].expires_at == 0); // daemon default TTL
}

TEST_CASE("skill_agent: /cancel <token> retires a pending approval, no LLM",
          "[skill_agent][approve][cancel]")
{
    auto llm = std::make_shared<ScriptedLlm>(); // empty script on purpose
    auto store = std::make_shared<ConversationStore>();
    store->append("sid", ChatMessage{"user", "watch BTC"});
    store->append("sid", ChatMessage{"assistant",
        R"([[approve:tok123:Watch BTC]][[watch:tok123:{"symbol":"BTC"}]])"});
    auto vault_watch = std::make_shared<FakeTool>(
        "vault_watch", "x", R"({"type":"object"})", R"({"watch_id":"w1"})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_watch};
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/cancel tok123"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("cancel") != std::string::npos);
    REQUIRE(llm->requests.empty());           // model was never consulted
    REQUIRE(vault_watch->invocations() == 0); // no server-side action

    // The cancel turn is persisted so the model has context next turn.
    auto history = store->history("sid");
    REQUIRE(history.size() == 4);
    REQUIRE(history[2].role == "user");
    REQUIRE(history[2].content == "/cancel tok123");
    REQUIRE(history[3].role == "assistant");

    REQUIRE(agent.handle(make_deliver("sid", "/approve tok123"), rc.channel()));
    CHECK(rc.seen.back().text.find("No pending watch") != std::string::npos);
    CHECK(vault_watch->invocations() == 0);
    CHECK(llm->requests.empty());
}

TEST_CASE("skill_agent: one tool round - search then synthesise",
          "[skill_agent][tool]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    // Round 1: model asks for web_search.
    llm->script.push_back(tool_call("call_1", "web_search",
                                    R"({"query":"latest iPhone price"})"));
    // Round 2: with tool result in history, model emits a final answer.
    llm->script.push_back(ok_text(
        "iPhone 17 is $899 [source: https://apple.com/iphone-17]"));

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "search the web",
        R"({"type":"object","properties":{"query":{"type":"string"}}})",
        "1. iPhone 17 Pro — $899 — https://apple.com/iphone-17");
    std::vector<std::shared_ptr<AgentTool>> tools = {search};

    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "current iPhone price?"),
                         rc.channel()));

    REQUIRE(llm->requests.size() == 2);
    REQUIRE(search->invocations() == 1);
    REQUIRE(search->seen_args()[0] == R"({"query":"latest iPhone price"})");

    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("$899") != std::string::npos);
    REQUIRE(rc.seen[0].text.find("[source:") != std::string::npos);

    // History: user + final assistant (no tool cruft).
    auto h = store->history("sid");
    REQUIRE(h.size() == 2);
    REQUIRE(h[1].content.find("$899") != std::string::npos);

    // Second LLM request must contain the tool result.
    const auto &req2 = llm->requests[1];
    bool found_tool_role = false;
    for (const auto &m : req2.messages)
    {
        if (m.role == "tool")
        {
            found_tool_role = true;
            REQUIRE(m.tool_call_id == "call_1");
            REQUIRE(m.name == "web_search");
            REQUIRE(m.content.find("iPhone 17 Pro") != std::string::npos);
        }
    }
    REQUIRE(found_tool_role);
    // The tools[] advertisement is present on every iteration.
    REQUIRE_FALSE(req2.tools.empty());
}

TEST_CASE("skill_agent: empty tool args normalize to {}",
          "[skill_agent][tool][args]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(tool_call("c1", "web_search", ""));
    llm->script.push_back(ok_text("done"));

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "s", "{}", "ok");
    SkillAgent agent(small_cfg(), llm, store,
                     std::vector<std::shared_ptr<AgentTool>>{search});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "nullary?"), rc.channel()));
    REQUIRE(search->invocations() == 1);
    REQUIRE(search->seen_args()[0] == "{}");
}

TEST_CASE("skill_agent: fenced / double-encoded tool args normalize",
          "[skill_agent][tool][args]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(tool_call(
        "c1", "web_search",
        "```json\n{\"query\":\"btc\"}\n```"));
    llm->script.push_back(tool_call(
        "c2", "web_search",
        "\"{\\\"query\\\":\\\"eth\\\"}\""));
    llm->script.push_back(ok_text("done"));

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "s", "{}", "ok");
    SkillAgent agent(small_cfg(), llm, store,
                     std::vector<std::shared_ptr<AgentTool>>{search});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "prices"), rc.channel()));
    REQUIRE(search->invocations() == 2);
    REQUIRE(search->seen_args()[0] == R"({"query":"btc"})");
    REQUIRE(search->seen_args()[1] == R"({"query":"eth"})");
}

TEST_CASE("skill_agent: double-encoded tool arguments obey the nesting limit",
          "[skill_agent][tool]")
{
    const std::string args = "{\"value\":" + std::string(66, '[') + "0" + std::string(66, ']') + "}";
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(tool_call("call-depth", "fixture", nlohmann::json(args).dump()));
    llm->script.push_back(ok_text("Rejected invalid arguments."));
    auto tool = std::make_shared<FakeTool>("fixture", "Fixture.", R"({})", "ok");
    SkillAgent agent(small_cfg(), llm, std::make_shared<ConversationStore>(), {tool});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "test arguments"), rc.channel()));
    REQUIRE(llm->requests.size() == 2);
    CHECK(tool->invocations() == 0);
    CHECK(llm->requests.back().messages.back().content.find("64 levels") != std::string::npos);
}

TEST_CASE("skill_agent: invalid tool args rejected before invoke",
          "[skill_agent][tool][args]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(tool_call("c1", "web_search", "{not-json"));
    llm->script.push_back(ok_text("recovered"));

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "s", "{}", "should-not-run");
    SkillAgent agent(small_cfg(), llm, store,
                     std::vector<std::shared_ptr<AgentTool>>{search});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "bad args"), rc.channel()));
    REQUIRE(search->invocations() == 0);

    const auto &req2 = llm->requests[1];
    bool found = false;
    for (const auto &m : req2.messages)
    {
        if (m.role == "tool")
        {
            found = true;
            REQUIRE(m.content.find("ERROR") != std::string::npos);
            REQUIRE(m.content.find("valid JSON") != std::string::npos);
        }
    }
    REQUIRE(found);
}

TEST_CASE("skill_agent: non-object tool args rejected before invoke",
          "[skill_agent][tool][args]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(tool_call("c1", "web_search", R"(["query"])"));
    llm->script.push_back(ok_text("recovered"));

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "s", "{}", "should-not-run");
    SkillAgent agent(small_cfg(), llm, store,
                     std::vector<std::shared_ptr<AgentTool>>{search});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "array args"), rc.channel()));
    REQUIRE(search->invocations() == 0);

    bool found = false;
    for (const auto &m : llm->requests[1].messages)
    {
        if (m.role == "tool")
        {
            found = true;
            REQUIRE(m.content.find("JSON object") != std::string::npos);
        }
    }
    REQUIRE(found);
}

TEST_CASE("skill_agent: two tool rounds - search then fetch then answer",
          "[skill_agent][tool][multiround]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(tool_call("call_1", "web_search",
                                    R"({"query":"foo"})"));
    llm->script.push_back(tool_call("call_2", "web_fetch",
                                    R"({"url":"https://example.com"})"));
    llm->script.push_back(ok_text("Final synthesised answer."));

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "s", "{}",
        "Top result: https://example.com");
    auto fetch = std::make_shared<FakeTool>(
        "web_fetch", "f", "{}",
        "Body of example.com");

    SkillAgent agent(small_cfg(), llm, store,
                     std::vector<std::shared_ptr<AgentTool>>{search, fetch});
    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "what's on example.com?"),
                         rc.channel()));

    REQUIRE(llm->requests.size() == 3);
    REQUIRE(search->invocations() == 1);
    REQUIRE(fetch->invocations() == 1);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "Final synthesised answer.");

    // Third request should have BOTH tool replies threaded in.
    const auto &req3 = llm->requests[2];
    int tool_msgs = 0;
    for (const auto &m : req3.messages)
        if (m.role == "tool")
            ++tool_msgs;
    REQUIRE(tool_msgs == 2);
}

TEST_CASE("skill_agent: unknown tool name surfaces as an error tool message",
          "[skill_agent][tool][unknown]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(tool_call("c1", "nonexistent_tool", R"({})"));
    // The model recovers and answers anyway.
    llm->script.push_back(ok_text("Sorry — I cannot do that."));

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "use the missing tool"),
                         rc.channel()));

    REQUIRE(llm->requests.size() == 2);
    const auto &req2 = llm->requests[1];
    bool found = false;
    for (const auto &m : req2.messages)
    {
        if (m.role == "tool")
        {
            REQUIRE(m.content.find("ERROR") != std::string::npos);
            REQUIRE(m.content.find("nonexistent_tool") != std::string::npos);
            found = true;
        }
    }
    REQUIRE(found);
    REQUIRE(rc.seen[0].text == "Sorry — I cannot do that.");
}

TEST_CASE("skill_agent: max_iterations forces a final answer (tool_choice=none)",
          "[skill_agent][iterations]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    AgentSkillConfig cfg = small_cfg();
    cfg.max_iterations = 2; // tight cap to exercise the forcing path

    // Iteration 1: model emits a tool call. We execute it.
    llm->script.push_back(tool_call("c1", "web_search", R"({"query":"x"})"));
    // Iteration 2 (last): bridge sets tool_choice="none". Model
    // returns a plain final answer this time.
    llm->script.push_back(ok_text("Forced final answer."));

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "s", "{}", "search hits...");
    SkillAgent agent(cfg, llm, store,
                     std::vector<std::shared_ptr<AgentTool>>{search});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "loop me"), rc.channel()));

    REQUIRE(llm->requests.size() == 2);
    // The SECOND (last permitted) request must carry tool_choice="none".
    REQUIRE(llm->requests[1].tool_choice == "none");
    // The first request leaves tool_choice unset (empty = "auto").
    REQUIRE(llm->requests[0].tool_choice.empty());
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "Forced final answer.");
}

TEST_CASE("skill_agent: forced-final empty response is retried",
          "[skill_agent][iterations][recovery]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    AgentSkillConfig cfg = small_cfg();
    cfg.max_iterations = 2;

    llm->script.push_back(tool_call("c1", "web_search", R"({"query":"eth"})"));

    ChatCompletionResult empty_final;
    empty_final.status = ChatCompletionStatus::Ok;
    empty_final.finish_reason = "stop";
    llm->script.push_back(std::move(empty_final));

    llm->script.push_back(ok_text("Recovered after the final-round nudge."));

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "s", "{}", "ETH snapshot...");
    SkillAgent agent(cfg, llm, store,
                     std::vector<std::shared_ptr<AgentTool>>{search});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "current ETH price?"),
                         rc.channel()));

    REQUIRE(llm->requests.size() == 3);
    REQUIRE(search->invocations() == 1);
    REQUIRE(llm->requests[1].tool_choice == "none");
    REQUIRE(llm->requests[2].tool_choice == "none");

    bool nudge_present = false;
    for (const auto &m : llm->requests[2].messages)
    {
        if (m.role == "user" &&
            m.content.find("TEST_RETRY_NUDGE") != std::string::npos)
        {
            nudge_present = true;
        }
    }
    REQUIRE(nudge_present);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "Recovered after the final-round nudge.");
}

TEST_CASE("skill_agent: tool progress clears stale empty-retry reasoning",
          "[skill_agent][recovery][tool]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    AgentSkillConfig cfg = small_cfg();
    cfg.max_iterations = 2;

    ChatCompletionResult first_empty;
    first_empty.status = ChatCompletionStatus::Ok;
    first_empty.reasoning_content = "stale pre-tool reasoning";
    llm->script.push_back(std::move(first_empty));

    llm->script.push_back(tool_call("c1", "web_search", R"({"query":"eth"})"));

    ChatCompletionResult empty_after_tool;
    empty_after_tool.status = ChatCompletionStatus::Ok;
    llm->script.push_back(empty_after_tool);
    llm->script.push_back(empty_after_tool);

    auto store = std::make_shared<ConversationStore>();
    auto search = std::make_shared<FakeTool>(
        "web_search", "s", "{}", "ETH snapshot...");
    SkillAgent agent(cfg, llm, store,
                     std::vector<std::shared_ptr<AgentTool>>{search});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "current ETH price?"),
                         rc.channel()));

    REQUIRE(llm->requests.size() == 4);
    REQUIRE(search->invocations() == 1);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("stale pre-tool reasoning") ==
            std::string::npos);
    REQUIRE(rc.seen[0].text.find("/clear") != std::string::npos);
}

TEST_CASE("skill_agent: no tools configured - degrades to a plain chat call",
          "[skill_agent][no-tools]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text("Plain answer."));

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "anything"), rc.channel()));

    REQUIRE(llm->requests.size() == 1);
    // No tools advertised when none are configured.
    REQUIRE(llm->requests[0].tools.empty());
    REQUIRE(llm->requests[0].tool_choice.empty());
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "Plain answer.");
}

TEST_CASE("skill_agent: empty prompt -> usage hint, no model call",
          "[skill_agent][empty]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", ""), rc.channel()));
    REQUIRE(llm->requests.empty());
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("Usage:") != std::string::npos);
}

TEST_CASE("current_time: returns UTC + local + weekday + ISO week",
          "[agent_tool][current_time]")
{
    // Pin the clock so the assertions don't drift across runs. The
    // chosen instant — unix 1779719538 → 2026-05-25T14:32:18Z — is a
    // Monday in UTC and falls in ISO week 22 of 2026, so the tool's
    // weekday/iso_week fields are deterministic. (Verified with `date
    // -j -u -f "%Y-%m-%dT%H:%M:%SZ" "2026-05-25T14:32:18Z" "+%s".)
    using namespace std::chrono;
    const auto pinned = system_clock::from_time_t(1779719538);

    y_llm_bridge::CurrentTimeTool tool(
        [pinned]
        { return pinned; });

    REQUIRE(tool.name() == "current_time");
    REQUIRE(tool.parameters_schema_json().find("\"properties\"") != std::string::npos);

    const auto r = tool.invoke("{}");
    REQUIRE(r.ok);
    REQUIRE(r.content.find("2026-05-25T14:32:18Z") != std::string::npos);
    REQUIRE(r.content.find("Monday") != std::string::npos);
    REQUIRE(r.content.find("2026-W22") != std::string::npos);
    REQUIRE(r.content.find("1779719538") != std::string::npos);
}

TEST_CASE("current_time: ignores arguments (nullary tool)",
          "[agent_tool][current_time]")
{
    y_llm_bridge::CurrentTimeTool tool;
    // Even when the model passes garbage arguments, the tool should
    // succeed — there's nothing to validate.
    const auto r = tool.invoke(R"({"unused":"ignored"})");
    REQUIRE(r.ok);
    REQUIRE(r.content.find("Current time (UTC):") != std::string::npos);
}

TEST_CASE("vault tool catalogue includes watch status tools",
          "[agent_tool][vault]")
{
    const auto specs = y_llm_bridge::default_vault_tool_specs();
    std::vector<std::string> names;
    for (const auto &spec : specs)
        names.push_back(spec.name);

    auto has = [&](const std::string &name)
    {
        return std::find(names.begin(), names.end(), name) != names.end();
    };

    REQUIRE(has("vault_market_snapshot"));
    REQUIRE(has("vault_watch"));
    REQUIRE(has("vault_watches"));
    REQUIRE(has("vault_unwatch"));
    REQUIRE(has("vault_alerts"));

    auto watch = std::find_if(specs.begin(), specs.end(), [](const auto &spec)
                              { return spec.name == "vault_watch"; });
    REQUIRE(watch != specs.end());
    auto schema = nlohmann::json::parse(watch->parameters_schema_json);
    REQUIRE(schema["properties"]["expires_in_hours"]["default"] == 720);
    REQUIRE(watch->description.find("expires_in_hours to 720") != std::string::npos);
}

TEST_CASE("skill_agent: empty content with reasoning_content - retry preferred over reasoning",
          "[skill_agent][recovery][priority]")
{
    // The bug this guards against: when the first response is empty
    // content + reasoning_content, the agent must RETRY before falling
    // back to reasoning. gpt-oss almost always populates
    // reasoning_content alongside any tool-using turn, so bailing
    // straight to reasoning would deny the user a polished answer that
    // a simple nudge could produce.
    auto llm = std::make_shared<ScriptedLlm>();

    // 1st response: empty content + reasoning (the gpt-oss case).
    ChatCompletionResult r;
    r.status = ChatCompletionStatus::Ok;
    r.content = "";
    r.reasoning_content = "Internal chain of thought about the weather.";
    llm->script.push_back(std::move(r));

    // 2nd response (after nudge): real final answer.
    llm->script.push_back(ok_text("The weather tomorrow is sunny."));

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "weather tomorrow?"),
                         rc.channel()));

    // Two LLM calls — retry happened.
    REQUIRE(llm->requests.size() == 2);
    REQUIRE(rc.seen.size() == 1);
    // Final answer is the second response, NOT the reasoning content.
    REQUIRE(rc.seen[0].text == "The weather tomorrow is sunny.");
    // No prefix leak.
    REQUIRE(rc.seen[0].text.find("model returned only reasoning") ==
            std::string::npos);
    REQUIRE(rc.seen[0].text.find("Internal chain of thought") ==
            std::string::npos);
}

TEST_CASE("skill_agent: reasoning content is NEVER surfaced to the user",
          "[skill_agent][recovery][no-reasoning-leak]")
{
    // POLICY: the model's reasoning_content channel contains third-
    // person analysis ("the user wants to know X..."). Leaking it as
    // the user-visible reply reads as if the agent is talking ABOUT
    // the user, not TO them. The bridge must NEVER substitute reasoning
    // for content — even when both the original call and the retry
    // come back empty. Instead, return an actionable fallback message
    // and log the reasoning to stderr for operator debugging.
    auto llm = std::make_shared<ScriptedLlm>();

    // 1st response: empty content, reasoning carries third-person text.
    ChatCompletionResult r1;
    r1.status = ChatCompletionStatus::Ok;
    r1.content = "";
    r1.reasoning_content = "The user wants to know about tomorrow's weather. "
                           "I should call weather_lookup but that tool isn't "
                           "available.";
    llm->script.push_back(std::move(r1));

    // 2nd (after nudge): COMPLETELY empty.
    ChatCompletionResult r2;
    r2.status = ChatCompletionStatus::Ok;
    llm->script.push_back(std::move(r2));

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "weather tomorrow?"),
                         rc.channel()));

    REQUIRE(llm->requests.size() == 2);
    REQUIRE(rc.seen.size() == 1);
    // The reasoning text MUST NOT appear in the user-visible reply.
    REQUIRE(rc.seen[0].text.find("The user wants to know") ==
            std::string::npos);
    REQUIRE(rc.seen[0].text.find("weather_lookup") ==
            std::string::npos);
    // User sees the actionable fallback instead (no tool failure path,
    // so the generic "couldn't produce an answer" branch fires — and
    // mentions /clear as the recovery hint).
    REQUIRE(rc.seen[0].text.find("/clear") != std::string::npos);
}

TEST_CASE("skill_agent: both retry and reasoning empty -> actionable message",
          "[skill_agent][recovery][no-response]")
{
    // When the model genuinely gives up (no content, no reasoning,
    // even after retry), we should emit something the user can act on
    // — NOT the cryptic "(no response)" we used to ship.
    auto llm = std::make_shared<ScriptedLlm>();

    ChatCompletionResult r;
    r.status = ChatCompletionStatus::Ok;
    llm->script.push_back(r);
    llm->script.push_back(std::move(r));

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "anything"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    // No mention of "(no response)".
    REQUIRE(rc.seen[0].text.find("(no response)") == std::string::npos);
    // Mentions /clear so the user knows the next step.
    REQUIRE(rc.seen[0].text.find("/clear") != std::string::npos);
}

TEST_CASE("skill_agent: reasoning on both attempts still hidden from user",
          "[skill_agent][recovery][no-reasoning-leak]")
{
    // Twin of the previous test: when BOTH the original and the retry
    // produce reasoning_content but no final-channel content, neither
    // piece of reasoning may leak to the user. The bridge picks the
    // generic fallback and logs both reasoning strings to stderr.
    auto llm = std::make_shared<ScriptedLlm>();

    ChatCompletionResult r1;
    r1.status = ChatCompletionStatus::Ok;
    r1.content = "";
    r1.reasoning_content = "first-round reasoning that must not leak";
    llm->script.push_back(std::move(r1));

    ChatCompletionResult r2;
    r2.status = ChatCompletionStatus::Ok;
    r2.content = "";
    r2.reasoning_content = "second-round reasoning that also must not leak";
    llm->script.push_back(std::move(r2));

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "rain tomorrow?"),
                         rc.channel()));

    REQUIRE(llm->requests.size() == 2);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("first-round reasoning") ==
            std::string::npos);
    REQUIRE(rc.seen[0].text.find("second-round reasoning") ==
            std::string::npos);
    REQUIRE(rc.seen[0].text.find("/clear") != std::string::npos);
}

TEST_CASE("skill_agent: empty content + no reasoning -> one-shot retry with nudge",
          "[skill_agent][recovery][retry]")
{
    // First response is genuinely empty (no tool calls, no reasoning).
    // SkillAgent should append a synthetic user nudge and try again.
    // Second response carries the real answer.
    auto llm = std::make_shared<ScriptedLlm>();
    ChatCompletionResult empty;
    empty.status = ChatCompletionStatus::Ok;
    llm->script.push_back(std::move(empty));
    llm->script.push_back(ok_text("Recovered final answer."));

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "say hi"), rc.channel()));
    REQUIRE(llm->requests.size() == 2);
    // The second request must contain the synthetic nudge as a user
    // turn after the (empty) assistant turn was implicitly skipped —
    // we don't echo the empty assistant, so messages should be:
    // system + user("say hi") + user(nudge).
    const auto &req2 = llm->requests[1];
    int user_count = 0;
    bool nudge_present = false;
    for (const auto &m : req2.messages)
    {
        if (m.role == "user")
        {
            ++user_count;
            // Match on the test marker set in small_cfg(). The real
            // default nudge lives in AgentSkillConfig and is exercised
            // through the example prompts.json — pinning it here would
            // turn every prompt tweak into a test failure.
            if (m.content.find("TEST_RETRY_NUDGE") != std::string::npos)
            {
                nudge_present = true;
            }
        }
    }
    REQUIRE(user_count == 2);
    REQUIRE(nudge_present);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "Recovered final answer.");
    // History stores the ORIGINAL user prompt, not the nudge.
    auto h = store->history("sid");
    REQUIRE(h.size() == 2);
    REQUIRE(h[0].content == "say hi");
}

TEST_CASE("skill_agent: the model cannot dispatch an approval-gated tool",
          "[skill_agent][approve]")
{
    // vault_watch's Vault challenge is completed by the bridge itself, so the
    // user's /approve is the only consent. A model talked into calling it on
    // an ordinary turn (a fetched page, a headline) must be refused.
    struct GatedTool : FakeTool
    {
        using FakeTool::FakeTool;
        bool requires_user_approval() const override { return true; }
    };
    const std::string args =
        R"({"symbol":"ETH","condition":{"kind":"price_delta","magnitude":1},"expires_in_hours":24})";

    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(tool_call("call_1", "vault_watch", args));
    llm->script.push_back(ok_text("I need your approval first."));
    auto gated = std::make_shared<GatedTool>("vault_watch", "x", R"({"type":"object"})",
                                             R"({"watch_id":"0x42"})");
    SkillAgent agent(small_cfg(), llm, std::make_shared<ConversationStore>(),
                     std::vector<std::shared_ptr<AgentTool>>{gated});
    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "watch ETH for any $1 move"), rc.channel()));
    REQUIRE(gated->invocations() == 0);


}

TEST_CASE("skill_agent: non-/approve turn does NOT force tool_choice",
          "[skill_agent][approve][tool_choice]")
{
    // Sanity: a normal "what's BTC at" question shouldn't get
    // tool_choice forced on it — the model needs to pick the right
    // tool (vault_market_snapshot, not vault_watch) on its own.
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text("BTC is at 67000."));

    auto vault_watch = std::make_shared<FakeTool>(
        "vault_watch",
        "Register a Vault-side alert.",
        R"({"type":"object"})",
        R"({"watch_id":"0x42"})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_watch};

    SkillAgent agent(small_cfg(), llm,
                     std::make_shared<ConversationStore>(), std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "what's BTC at?"), rc.channel()));
    REQUIRE(llm->requests.size() == 1);

    // Empty tool_choice = "let the server decide" (auto). NOT vault_watch.
    REQUIRE(llm->requests[0].tool_choice.find("vault_watch") == std::string::npos);
}

TEST_CASE("skill_agent: /approve bypass - companion [[watch:TOKEN:JSON]] invokes vault_watch without LLM",
          "[skill_agent][approve][bypass]")
{
    // Sets up the realistic Step-1/Step-2 sequence:
    //   prior assistant turn: "I'll set up a watch.\n
    //                          [[approve:tok99:Watch ETH for $100, 24h]]\n
    //                          [[watch:tok99:{json args}]]"
    //   user turn:  "/approve tok99"
    // SkillAgent should NEVER call the LLM. It should invoke
    // vault_watch directly with confirm_token=tok99 injected, format
    // a watch_id reply, and persist the bypass ack to history.
    auto llm = std::make_shared<ScriptedLlm>();
    // No script entries — if the LLM is called, the test fails on
    // ScriptedLlm::chat_completion() running off the end.

    auto vault_watch = std::make_shared<FakeTool>(
        "vault_watch",
        "Register a Vault-side alert.",
        R"({"type":"object"})",
        R"({"watch_id":"0x7B"})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_watch};

    auto store = std::make_shared<ConversationStore>();
    store->append("sid", ChatMessage{"user", "watch ETH for $100"});
    store->append("sid", ChatMessage{"assistant",
                                     "Set up a watch.\n"
                                     "[[approve:tok99:Watch ETH for $100, 24h]]\n"
                                     "[[watch:tok99:{\"symbol\":\"ETH\","
                                     "\"condition\":{\"kind\":\"price_breaks\","
                                     "\"threshold\":100,"
                                     "\"direction\":\"above\"},"
                                     "\"note\":\"quoted ]] in JSON\","
                                     "\"expires_in_hours\":24}]]"});

    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/approve tok99"), rc.channel()));

    // The LLM must not have been touched.
    REQUIRE(llm->requests.empty());

    // vault_watch must have been invoked exactly once, with the JSON
    // args from the [[watch:...]] block AND confirm_token injected.
    REQUIRE(vault_watch->invocations() == 1);
    REQUIRE_FALSE(vault_watch->seen_args().empty());
    const std::string seen = vault_watch->seen_args().back();
    REQUIRE(seen.find("\"symbol\":\"ETH\"") != std::string::npos);
    REQUIRE(seen.find("\"confirm_token\":\"tok99\"") != std::string::npos);
    REQUIRE(seen.find("\"notify_session_id\":\"sid\"") != std::string::npos);
    REQUIRE(seen.find("\"threshold\":100") != std::string::npos);
    CHECK(seen.find("quoted ]] in JSON") != std::string::npos);

    // The visible reply should mention the watch_id from the canned
    // tool result so the user has confirmation.
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("0x7B") != std::string::npos);

    // The visible reply also carries the hidden `[[watched:...]]`
    // machine marker so the iOS bubble can bind the approval token to
    // the new watch_id (for the long-press "Cancel watch" path).
    REQUIRE(rc.seen[0].text.find("[[watched:tok99:0x7B]]") != std::string::npos);

    // History must capture the bypass ack so subsequent LLM turns see
    // that the watch was registered and don't try to re-fire it.
    auto h = store->history("sid");
    REQUIRE(h.size() >= 2);
    REQUIRE(h.back().role == "assistant");
    REQUIRE(h.back().content.find("[[ack:tok99:bypass_invoked]]") != std::string::npos);

    REQUIRE(agent.handle(make_deliver("sid", "/approve tok99"), rc.channel()));
    CHECK(rc.seen.back().text.find("No pending watch") != std::string::npos);
    CHECK(vault_watch->invocations() == 1);
    CHECK(llm->requests.empty());
}

TEST_CASE("skill_agent: /unwatch <watch_id> bypass - direct vault_unwatch, no LLM",
          "[skill_agent][unwatch][bypass]")
{
    // Mirrors the /approve bypass test. The iOS bubble issues
    // "/unwatch <watch_id>" when the user touch-and-holds an already-
    // approved button and confirms cancel. The bridge must invoke
    // vault_unwatch directly and never touch the LLM, so cancellation
    // is deterministic and instant.
    auto llm = std::make_shared<ScriptedLlm>();
    // Empty script — any LLM call would run off the end and the test
    // would fail with a Catch2 assertion inside ScriptedLlm.

    auto vault_unwatch = std::make_shared<FakeTool>(
        "vault_unwatch",
        "Cancel a Vault-side watch by id.",
        R"({"type":"object","properties":{"watch_id":{"type":"string"}}})",
        R"({"watch_id":"0x7B","removed":true})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_unwatch};

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/unwatch 0x7B"), rc.channel()));

    // The LLM must not have been touched.
    REQUIRE(llm->requests.empty());

    // vault_unwatch must have been invoked exactly once with the right
    // watch_id (no hallucinated args, no extra fields).
    REQUIRE(vault_unwatch->invocations() == 1);
    REQUIRE_FALSE(vault_unwatch->seen_args().empty());
    const std::string seen = vault_unwatch->seen_args().back();
    REQUIRE(seen.find("\"watch_id\":\"0x7B\"") != std::string::npos);

    // Visible reply should confirm the cancel by id.
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("0x7B") != std::string::npos);
    REQUIRE(rc.seen[0].text.find("cancel") != std::string::npos);

    // History must capture the unwatch bypass anchor so subsequent
    // turns know the watch is gone.
    auto h = store->history("sid");
    REQUIRE(h.size() >= 2);
    REQUIRE(h.back().role == "assistant");
    REQUIRE(h.back().content.find("[[unwatched:0x7B:bypass_invoked]]") != std::string::npos);
}

TEST_CASE("skill_agent: /unwatch with removed=false reports already-inactive",
          "[skill_agent][unwatch][bypass]")
{
    // The receptacle returns {"removed":false} when the id isn't in
    // the store (already expired / cancelled / wrong id). The bridge
    // should treat that as a soft outcome, not a hard error.
    auto llm = std::make_shared<ScriptedLlm>();

    auto vault_unwatch = std::make_shared<FakeTool>(
        "vault_unwatch", "Cancel a Vault-side watch by id.", R"({})",
        R"({"watch_id":"missing-id","removed":false})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_unwatch};

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/unwatch missing-id"),
                         rc.channel()));
    REQUIRE(llm->requests.empty());
    REQUIRE(vault_unwatch->invocations() == 1);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("already inactive") != std::string::npos);
}

TEST_CASE("skill_agent: /unwatchall bypass cancels all active watches without LLM",
          "[skill_agent][unwatchall][bypass]")
{
    auto llm = std::make_shared<ScriptedLlm>();

    auto vault_watches = std::make_shared<FakeTool>(
        "vault_watches", "List active watches.", R"({})",
        R"({"watches":[{"watch_id":"w1"},{"watch_id":"w2"}]})");
    auto vault_unwatch = std::make_shared<FakeTool>(
        "vault_unwatch", "Cancel.", R"({})",
        R"({"removed":true})");
    std::vector<std::shared_ptr<AgentTool>> tools = {
        vault_watches, vault_unwatch};

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/unwatchall"), rc.channel()));

    REQUIRE(llm->requests.empty());
    REQUIRE(vault_watches->invocations() == 1);
    REQUIRE(vault_watches->seen_args().back() == "{}");

    REQUIRE(vault_unwatch->invocations() == 2);
    const auto args = vault_unwatch->seen_args();
    REQUIRE(args[0].find("\"watch_id\":\"w1\"") != std::string::npos);
    REQUIRE(args[1].find("\"watch_id\":\"w2\"") != std::string::npos);

    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("Cancelled 2 active watches") != std::string::npos);

    auto h = store->history("sid");
    REQUIRE(h.size() >= 2);
    REQUIRE(h.back().content.find("[[unwatched:w1:bypass_invoked]]") != std::string::npos);
    REQUIRE(h.back().content.find("[[unwatched:w2:bypass_invoked]]") != std::string::npos);
    REQUIRE(h.back().content.find("[[unwatchall:2:bypass_invoked]]") != std::string::npos);
}

TEST_CASE("skill_agent: /unwatchall with no active watches is a no-op",
          "[skill_agent][unwatchall][bypass]")
{
    auto llm = std::make_shared<ScriptedLlm>();

    auto vault_watches = std::make_shared<FakeTool>(
        "vault_watches", "List active watches.", R"({})",
        R"({"watches":[]})");
    auto vault_unwatch = std::make_shared<FakeTool>(
        "vault_unwatch", "Cancel.", R"({})",
        R"({"removed":true})");
    std::vector<std::shared_ptr<AgentTool>> tools = {
        vault_watches, vault_unwatch};

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "   /unwatchall  "),
                         rc.channel()));

    REQUIRE(llm->requests.empty());
    REQUIRE(vault_watches->invocations() == 1);
    REQUIRE(vault_unwatch->invocations() == 0);
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text == "No active watches to cancel.");

    auto h = store->history("sid");
    REQUIRE(h.size() >= 2);
    REQUIRE(h.back().content.find("[[unwatchall:0:bypass_invoked]]") != std::string::npos);
}

TEST_CASE("skill_agent: /unwatch <approval-token> resolves real watch_id from history",
          "[skill_agent][unwatch][bypass]")
{
    // iOS sends /unwatch <approval-token> when the [[watched:…]]
    // marker is missing locally (legacy bypass replies, or the marker
    // got stripped). The bridge must scan conversation history for
    // the matching `[[watched:<token>:<watch_id>]]` and call
    // vault_unwatch with the REAL watch_id rather than the token —
    // otherwise vault_unwatch would return removed=false and the user
    // sees "already inactive" while the watch keeps firing.
    auto llm = std::make_shared<ScriptedLlm>();

    auto vault_unwatch = std::make_shared<FakeTool>(
        "vault_unwatch", "Cancel.",
        R"({"type":"object","properties":{"watch_id":{"type":"string"}}})",
        R"({"watch_id":"real-wid-42","removed":true})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_unwatch};

    auto store = std::make_shared<ConversationStore>();
    // Prior bypass reply that bound token `tok-abc` to real id `real-wid-42`.
    store->append("sid", ChatMessage{"user", "watch BTC over 100k"});
    store->append("sid", ChatMessage{"assistant",
                                     "Watch registered (id `real-wid-42`). I'll narrate when it triggers.\n"
                                     "[[watched:tok-abc:real-wid-42]]\n"
                                     "[[ack:tok-abc:bypass_invoked]]"});
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/unwatch tok-abc"), rc.channel()));
    REQUIRE(llm->requests.empty());

    // vault_unwatch must have been called with the RESOLVED watch_id,
    // not the raw token.
    REQUIRE(vault_unwatch->invocations() == 1);
    const std::string seen = vault_unwatch->seen_args().back();
    REQUIRE(seen.find("\"watch_id\":\"real-wid-42\"") != std::string::npos);
    REQUIRE(seen.find("tok-abc") == std::string::npos);

    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("real-wid-42") != std::string::npos);
    REQUIRE(rc.seen[0].text.find("cancel") != std::string::npos);
}

TEST_CASE("skill_agent: /unwatch falls back to legacy 'Watch registered (id `...`)' phrase",
          "[skill_agent][unwatch][bypass][legacy]")
{
    // Pre-feature bypass replies didn't emit `[[watched:…]]`; they only
    // had `[[ack:…:bypass_invoked]]` plus the human-readable
    // "Watch registered (id `XYZ`)" phrase. The bridge must still
    // recover the watch_id from THAT shape when the iOS client
    // (current build, but the watch was registered against an older
    // bridge that didn't emit the marker) sends /unwatch <token>.
    auto llm = std::make_shared<ScriptedLlm>();

    auto vault_unwatch = std::make_shared<FakeTool>(
        "vault_unwatch", "Cancel.", R"({})",
        R"({"watch_id":"legacy-id-7","removed":true})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_unwatch};

    auto store = std::make_shared<ConversationStore>();
    store->append("sid", ChatMessage{"assistant",
                                     // No [[watched:…]] line — the legacy shape.
                                     "Watch registered (id `legacy-id-7`). I'll narrate when it triggers.\n"
                                     "[[ack:tok-legacy:bypass_invoked]]"});
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/unwatch tok-legacy"),
                         rc.channel()));
    REQUIRE(llm->requests.empty());
    REQUIRE(vault_unwatch->invocations() == 1);
    const std::string seen = vault_unwatch->seen_args().back();
    REQUIRE(seen.find("\"watch_id\":\"legacy-id-7\"") != std::string::npos);
    REQUIRE(seen.find("tok-legacy") == std::string::npos);
}

TEST_CASE("skill_agent: /unwatch with no history match passes arg through unchanged",
          "[skill_agent][unwatch][bypass]")
{
    // When the arg matches no [[watched:…]] AND no legacy
    // "Watch registered" phrase in history, the bridge must pass the
    // arg straight through. This preserves the canonical iOS path
    // where the arg IS already a real watch_id from a recent
    // [[watched:…]] binding.
    auto llm = std::make_shared<ScriptedLlm>();

    auto vault_unwatch = std::make_shared<FakeTool>(
        "vault_unwatch", "Cancel.", R"({})",
        R"({"watch_id":"raw-wid","removed":true})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_unwatch};

    auto store = std::make_shared<ConversationStore>();
    // Empty history — nothing to resolve from.
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/unwatch raw-wid"),
                         rc.channel()));
    REQUIRE(vault_unwatch->invocations() == 1);
    REQUIRE(vault_unwatch->seen_args().back().find("\"watch_id\":\"raw-wid\"") != std::string::npos);
}

TEST_CASE("skill_agent: /unwatch with no vault_unwatch tool falls through to LLM",
          "[skill_agent][unwatch][bypass]")
{
    // If the bridge happens to be running without the vault_unwatch
    // tool wired (custom-config setups), the /unwatch command must
    // still be tractable — fall back to the regular LLM path rather
    // than failing silently.
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text(
        "I don't have a way to cancel watches in this build."));
    std::vector<std::shared_ptr<AgentTool>> tools = {}; // no vault_unwatch
    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/unwatch 0xDEAD"),
                         rc.channel()));
    REQUIRE(llm->requests.size() == 1); // LLM was the fallback
}

TEST_CASE("skill_agent: /unwatch rejects garbage watch_id (no shell injection surface)",
          "[skill_agent][unwatch][bypass]")
{
    // The bridge MUST refuse a watch_id with characters outside
    // [A-Za-z0-9_-]. Otherwise the LLM-history line "[[unwatched:...]]"
    // could be poisoned and a maliciously-crafted message ("/unwatch
    // ../../etc/passwd") would reach vault_unwatch unsanitised.
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text("That doesn't look like a watch id."));
    auto vault_unwatch = std::make_shared<FakeTool>(
        "vault_unwatch", "Cancel.", R"({})",
        R"({"watch_id":"x","removed":true})");
    std::vector<std::shared_ptr<AgentTool>> tools = {vault_unwatch};
    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(
        make_deliver("sid", "/unwatch ../../etc/passwd"), rc.channel()));
    // Bypass must NOT fire — vault_unwatch was untouched.
    REQUIRE(vault_unwatch->invocations() == 0);
    // LLM path took over (the only safe fallback for unparseable
    // commands).
    REQUIRE(llm->requests.size() == 1);
}

TEST_CASE("skill_agent: an unmatched approval cannot invoke the model or watch",
          "[skill_agent][approve][bypass]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    auto watch = std::make_shared<FakeTool>("vault_watch", "Watch.", R"({})",
                                            R"({"watch_id":"x"})");
    auto store = std::make_shared<ConversationStore>();
    store->append("sid", ChatMessage{"assistant", "[[approve:pending:Watch BTC]]"});
    store->append("other", ChatMessage{"assistant",
        R"([[approve:pending:Watch BTC]][[watch:pending:{"symbol":"BTC"}]])"});
    SkillAgent agent(small_cfg(), llm, store, {watch});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "/approve pending"), rc.channel()));
    CHECK(rc.seen[0].text.find("No pending watch") != std::string::npos);
    CHECK(llm->requests.empty());
    CHECK(watch->invocations() == 0);
}

TEST_CASE("skill_agent: ServerUnreachable on first call -> user-friendly reply",
          "[skill_agent][error]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    ChatCompletionResult err;
    err.status = ChatCompletionStatus::ServerUnreachable;
    err.error_message = "no route to host";
    llm->script.push_back(std::move(err));

    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "Q"), rc.channel()));
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("reachable") != std::string::npos);
    // No assistant turn captured on error.
    REQUIRE(store->history("sid").empty());
}

// ---------------------------------------------------------------------------
// Alert-subscription bypass — "(un)subscribe to alerts", "alerts on/off",
// "alert_sessions <action> [ids…]" resolve deterministically against the
// current session via the REAL AlertSessionsTool + NetAlertPump (list
// management needs no live mcp/llm/plugin), never touching the LLM.
// ---------------------------------------------------------------------------

namespace
{

    struct AlertBypassRig
    {
        std::shared_ptr<ScriptedLlm> llm;
        std::shared_ptr<y_llm_bridge::NetAlertPump> pump;
        std::shared_ptr<ConversationStore> store;
        std::unique_ptr<SkillAgent> agent;
    };

    // Stand-in for a monitoring server's `net_alert_prefs` MCP tool: records the calls the
    // bypass makes and answers with the same {ok, summary} shape the real tool
    // returns, so we can assert that "resume alerts" clears a mute too.
    class FakeAlertPrefsTool final : public AgentTool
    {
    public:
        std::vector<std::pair<std::string, std::string>> calls; // (session, args)

        std::string name() const override { return "net_alert_prefs"; }
        std::string description() const override { return "fake alert prefs"; }
        std::string parameters_schema_json() const override
        {
            return R"({"type":"object","properties":{}})";
        }
        ToolResult invoke(const std::string &args) override
        {
            return invoke_for_session({}, args);
        }
        ToolResult invoke_for_session(const std::string &session_id,
                                      const std::string &args) override
        {
            calls.emplace_back(session_id, args);
            ToolResult r;
            r.ok = true;
            r.content = R"({"ok":true,"action":"enable",)"
                        R"("summary":"All 9 network alert types are on."})";
            return r;
        }
    };

    AlertBypassRig make_alert_rig(std::vector<std::string> seeded = {},
                                  std::shared_ptr<FakeAlertPrefsTool> prefs = {})
    {
        AlertBypassRig rig;
        rig.llm = std::make_shared<ScriptedLlm>();
        // Empty script — any LLM call fails the test inside ScriptedLlm.
        y_llm_bridge::NetAlertPump::Config pc;
        pc.session_ids = std::move(seeded);
        rig.pump = std::make_shared<y_llm_bridge::NetAlertPump>(
            nullptr, nullptr, nullptr, std::move(pc));
        std::vector<std::shared_ptr<AgentTool>> tools = {
            std::make_shared<y_llm_bridge::AlertSessionsTool>(rig.pump)};
        if (prefs)
            tools.push_back(std::move(prefs));
        rig.store = std::make_shared<ConversationStore>();
        rig.agent = std::make_unique<SkillAgent>(small_cfg(), rig.llm,
                                                 rig.store, std::move(tools));
        return rig;
    }

    const std::string kSess = "00112233445566778899aabbccddeeff";
    const std::string kOther = "ffeeddccbbaa99887766554433221100";

} // namespace

TEST_CASE("skill_agent: 'subscribe to alerts' adds the current session, no LLM",
          "[skill_agent][alerts][bypass]")
{
    auto rig = make_alert_rig({kSess});
    ReplyCapture rc;

    for (const std::string phrase :
         {"subscribe to alerts", "Subscribe", "please subscribe me to alerts",
          "enable alerts", "alerts on", "Turn on network alerts.",
          "start alerts"})
    {
        rig.pump->set_session_ids({});
        REQUIRE(rig.agent->handle(make_deliver(kSess, phrase), rc.channel()));
        INFO("phrase: " << phrase);
        REQUIRE(rig.pump->session_ids() == std::vector<std::string>{kSess});
    }
    REQUIRE(rig.llm->requests.empty());

    // History anchor so later LLM turns know the subscription changed.
    auto h = rig.store->history(kSess);
    REQUIRE_FALSE(h.empty());
    REQUIRE(h.back().content.find("[[alert_sessions:add:bypass_invoked]]") != std::string::npos);
}

TEST_CASE("skill_agent: 'unsubscribe' / 'alerts off' removes the current "
          "session, no LLM",
          "[skill_agent][alerts][bypass]")
{
    auto rig = make_alert_rig();
    ReplyCapture rc;

    for (const std::string phrase :
         {"unsubscribe from alerts", "unsubscribe", "disable alerts",
          "alerts off", "stop alerts", "Mute alerts", "turn off the alerts"})
    {
        rig.pump->set_session_ids({kSess, kOther});
        REQUIRE(rig.agent->handle(make_deliver(kSess, phrase), rc.channel()));
        INFO("phrase: " << phrase);
        REQUIRE(rig.pump->session_ids() == std::vector<std::string>{kOther});
    }
    REQUIRE(rig.llm->requests.empty());
}

TEST_CASE("skill_agent: alert_sessions command form - bare lists, add/remove "
          "take explicit ids or default to current",
          "[skill_agent][alerts][bypass]")
{
    auto rig = make_alert_rig({kOther, kSess});
    rig.pump->set_session_ids({kOther});
    ReplyCapture rc;

    // Bare "alert_sessions" → list.
    REQUIRE(rig.agent->handle(make_deliver(kSess, "alert_sessions"),
                              rc.channel()));
    REQUIRE(rc.seen.back().text.find(kOther) != std::string::npos);

    // "alert_sessions add" (no ids) → current session.
    REQUIRE(rig.agent->handle(make_deliver(kSess, "alert_sessions add"),
                              rc.channel()));
    REQUIRE(rig.pump->session_ids() ==
            std::vector<std::string>{kOther, kSess});

    // Explicit id + 'current' keyword both work; uppercase hex is folded.
    REQUIRE(rig.agent->handle(
        make_deliver(kSess, "alert_sessions remove " + kOther + " current"),
        rc.channel()));
    REQUIRE(rig.pump->session_ids().empty());

    REQUIRE(rig.agent->handle(
        make_deliver(kSess,
                     "alert_sessions set 00112233445566778899AABBCCDDEEFF"),
        rc.channel()));
    REQUIRE(rig.pump->session_ids() == std::vector<std::string>{kSess});

    REQUIRE(rig.agent->handle(make_deliver(kSess, "alert_sessions clear"),
                              rc.channel()));
    REQUIRE(rig.pump->session_ids().empty());

    REQUIRE(rig.llm->requests.empty());
}

TEST_CASE("skill_agent: 'resume alerts' also clears a per-type alert mute",
          "[skill_agent][alerts][bypass]")
{
    // Re-subscribing while "stop sending RTT spike alerts" is still in force
    // would report success and then deliver nothing — the bypass must undo
    // both suppressions and report what is actually on.
    auto prefs = std::make_shared<FakeAlertPrefsTool>();
    auto rig = make_alert_rig({kSess}, prefs);
    rig.pump->set_session_ids({});
    ReplyCapture rc;

    REQUIRE(rig.agent->handle(make_deliver(kSess, "resume alerts"),
                              rc.channel()));
    REQUIRE(rig.pump->session_ids() == std::vector<std::string>{kSess});
    REQUIRE(prefs->calls.size() == 1);
    CHECK(prefs->calls[0].first == kSess); // scoped to this chat
    CHECK(prefs->calls[0].second.find("resume") != std::string::npos);
    // The provider's summary rides back to the user, not raw JSON.
    CHECK(rc.seen.back().text.find("All 9 network alert types are on.") != std::string::npos);
    CHECK(rc.seen.back().text.find("{\"ok\"") == std::string::npos);
    REQUIRE(rig.llm->requests.empty());
}

TEST_CASE("skill_agent: unsubscribing does not touch per-type alert prefs",
          "[skill_agent][alerts][bypass]")
{
    // Removing the session already stops everything; silently wiping the
    // user's per-type choices as a side effect would lose state they set.
    auto prefs = std::make_shared<FakeAlertPrefsTool>();
    auto rig = make_alert_rig({kSess}, prefs);
    ReplyCapture rc;

    REQUIRE(rig.agent->handle(make_deliver(kSess, "alerts off"), rc.channel()));
    REQUIRE(rig.pump->session_ids().empty());
    CHECK(prefs->calls.empty());
}

TEST_CASE("skill_agent: alert requests naming a type or a duration reach the LLM",
          "[skill_agent][alerts][bypass]")
{
    // These are net_alert_prefs requests, not alert_sessions ones. The bypass
    // must not hijack them — muting one kind of alert is not the same as
    // unsubscribing the chat from all of them.
    auto prefs = std::make_shared<FakeAlertPrefsTool>();
    auto rig = make_alert_rig({kSess}, prefs);
    ReplyCapture rc;

    for (const std::string phrase :
         {"stop sending RTT spike alerts", "suspend alerts for 3 hours",
          "pause traffic anomaly alerts", "which alerts are supported?",
          "mute rtt_spike alerts for 30 minutes"})
    {
        rig.llm->script.push_back(ok_text("LLM answer."));
        INFO("phrase: " << phrase);
        REQUIRE(rig.agent->handle(make_deliver(kSess, phrase), rc.channel()));
        // Still subscribed, and the bypass never fired.
        REQUIRE(rig.pump->session_ids() == std::vector<std::string>{kSess});
        REQUIRE(prefs->calls.empty());
        REQUIRE(rc.seen.back().text == "LLM answer.");
    }
}

TEST_CASE("skill_agent: fuzzy alert mentions fall through to the LLM",
          "[skill_agent][alerts][bypass]")
{
    auto rig = make_alert_rig({kOther});
    rig.llm->script.push_back(ok_text("LLM answer."));
    ReplyCapture rc;

    // A question that merely mentions alerts must NOT be hijacked.
    REQUIRE(rig.agent->handle(
        make_deliver(kSess, "why did the alerts stop yesterday?"),
        rc.channel()));
    REQUIRE(rig.llm->requests.size() == 1);
    REQUIRE(rig.pump->session_ids() == std::vector<std::string>{kOther});
    REQUIRE(rc.seen.back().text == "LLM answer.");
}

TEST_CASE("skill_agent: subscribe phrasing without an alert_sessions tool "
          "falls through to the LLM",
          "[skill_agent][alerts][bypass]")
{
    // The /agent (Vault) instance has no alert_sessions tool — the bypass
    // must never fire there.
    auto llm = std::make_shared<ScriptedLlm>();
    llm->script.push_back(ok_text("Vault agent reply."));
    auto store = std::make_shared<ConversationStore>();
    SkillAgent agent(small_cfg(), llm, store, {});

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver(kSess, "subscribe to alerts"),
                         rc.channel()));
    REQUIRE(llm->requests.size() == 1);
    REQUIRE(rc.seen.back().text == "Vault agent reply.");
}

// --- news_watch subject bypass (ynews) -------------------------------------
namespace
{

    // Purpose-built news_watch stand-in: responds by action, records seen args,
    // and lets a test seed the `list` payload so the remove path resolves ids.
    class NewsWatchStub : public AgentTool
    {
    public:
        std::string name() const override { return "news_watch"; }
        std::string description() const override { return "manage subject alerts"; }
        std::string parameters_schema_json() const override
        {
            return R"({"type":"object","properties":{"action":{"type":"string"},)"
                   R"("subject":{"type":"string"},"severity_min":{"type":"string"},)"
                   R"("watch_id":{"type":"string"},"session_id":{"type":"string"}}})";
        }
        ToolResult invoke(const std::string &args_json) override
        {
            seen.push_back(args_json);
            auto j = nlohmann::json::parse(args_json, nullptr, false);
            const std::string action =
                j.is_object() ? j.value("action", std::string{}) : std::string{};
            ToolResult r;
            r.ok = true;
            if (action == "add")
            {
                // Echo the request fields so the caller's reply reflects what was
                // stored (mirrors the real service's structured result).
                nlohmann::json a = {{"ok", true}, {"action", "add"}, {"watch_id", "w1"}, {"updated", updated_flag}};
                a["subject"] = j.value("subject", std::string{});
                if (j.contains("severity_min"))
                    a["severity_min"] = j["severity_min"];
                r.content = a.dump();
            }
            else if (action == "list")
                r.content = list_json;
            else if (action == "remove")
                r.content = R"({"ok":true,"action":"remove","removed":true})";
            else
                r.content = R"({"ok":false})";
            return r;
        }
        std::vector<std::string> seen;
        bool updated_flag = false;
        std::string list_json =
            R"({"ok":true,"action":"list","count":0,"watches":[]})";
    };

} // namespace

TEST_CASE("skill_agent: news_watch bypass - 'send critical alerts about X'",
          "[skill_agent][news_watch]")
{
    auto llm = std::make_shared<ScriptedLlm>(); // must NOT be consulted
    auto store = std::make_shared<ConversationStore>();
    auto nw = std::make_shared<NewsWatchStub>();
    std::vector<std::shared_ptr<AgentTool>> tools = {nw};
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(
        make_deliver("sid", "send critical alerts about iran war"),
        rc.channel()));

    REQUIRE(llm->requests.empty()); // deterministic, no LLM
    REQUIRE(nw->seen.size() == 1);
    auto args = nlohmann::json::parse(nw->seen[0]);
    REQUIRE(args["action"] == "add");
    REQUIRE(args["subject"] == "iran war");
    REQUIRE(args["severity_min"] == "critical");
    REQUIRE(rc.seen.size() == 1);
    REQUIRE(rc.seen[0].text.find("iran war") != std::string::npos);
}

TEST_CASE("skill_agent: news_watch bypass - 'watch <subject>' with no severity",
          "[skill_agent][news_watch]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    auto store = std::make_shared<ConversationStore>();
    auto nw = std::make_shared<NewsWatchStub>();
    std::vector<std::shared_ptr<AgentTool>> tools = {nw};
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "watch the us iran war"),
                         rc.channel()));
    REQUIRE(nw->seen.size() == 1);
    auto args = nlohmann::json::parse(nw->seen[0]);
    REQUIRE(args["action"] == "add");
    REQUIRE(args["subject"] == "us iran war"); // leading article stripped
    REQUIRE_FALSE(args.contains("severity_min"));
}

TEST_CASE("skill_agent: news_watch bypass - list + remove-by-subject",
          "[skill_agent][news_watch]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    auto store = std::make_shared<ConversationStore>();
    auto nw = std::make_shared<NewsWatchStub>();
    nw->list_json =
        R"({"ok":true,"action":"list","count":1,"watches":[)"
        R"({"watch_id":"w1","session_id":"sid","subject":"iran war",)"
        R"("keywords":["iran"],"severity_min":"critical"}]})";
    std::vector<std::shared_ptr<AgentTool>> tools = {nw};
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture list_rc;
    REQUIRE(agent.handle(make_deliver("sid", "list my watches"),
                         list_rc.channel()));
    REQUIRE(list_rc.seen[0].text.find("iran war") != std::string::npos);

    ReplyCapture rm_rc;
    REQUIRE(agent.handle(make_deliver("sid", "stop alerts about iran war"),
                         rm_rc.channel()));
    // A list call resolved the id, then a remove call fired for it.
    bool saw_remove = false;
    for (const auto &a : nw->seen)
    {
        auto j = nlohmann::json::parse(a, nullptr, false);
        if (j.is_object() && j.value("action", "") == "remove" &&
            j.value("watch_id", "") == "w1")
            saw_remove = true;
    }
    REQUIRE(saw_remove);
    REQUIRE(rm_rc.seen[0].text.find("Stopped 1 alert") != std::string::npos);
}

TEST_CASE("skill_agent: news_watch bypass - severity update forms",
          "[skill_agent][news_watch]")
{
    auto store = std::make_shared<ConversationStore>();

    SECTION("'set the severity floor for X to critical'")
    {
        auto llm = std::make_shared<ScriptedLlm>();
        auto nw = std::make_shared<NewsWatchStub>();
        nw->updated_flag = true; // subject already exists
        std::vector<std::shared_ptr<AgentTool>> tools = {nw};
        SkillAgent agent(small_cfg(), llm, store, std::move(tools));
        ReplyCapture rc;
        REQUIRE(agent.handle(make_deliver(
                                 "sid", "set the severity floor for iran war to critical"),
                             rc.channel()));
        REQUIRE(llm->requests.empty());
        REQUIRE(nw->seen.size() == 1);
        auto args = nlohmann::json::parse(nw->seen[0]);
        REQUIRE(args["action"] == "add");
        REQUIRE(args["subject"] == "iran war");
        REQUIRE(args["severity_min"] == "critical");
        REQUIRE(rc.seen[0].text.find("Updated") != std::string::npos);
    }

    SECTION("'only alert me about X if it's critical'")
    {
        auto llm = std::make_shared<ScriptedLlm>();
        auto nw = std::make_shared<NewsWatchStub>();
        std::vector<std::shared_ptr<AgentTool>> tools = {nw};
        SkillAgent agent(small_cfg(), llm, store, std::move(tools));
        ReplyCapture rc;
        REQUIRE(agent.handle(make_deliver(
                                 "sid", "only alert me about iran war if it's critical"),
                             rc.channel()));
        REQUIRE(nw->seen.size() == 1);
        auto args = nlohmann::json::parse(nw->seen[0]);
        REQUIRE(args["subject"] == "iran war");
        REQUIRE(args["severity_min"] == "critical");
    }

    SECTION("lowering: 'alert me about iran war if info' sets info floor")
    {
        auto llm = std::make_shared<ScriptedLlm>();
        auto nw = std::make_shared<NewsWatchStub>();
        std::vector<std::shared_ptr<AgentTool>> tools = {nw};
        SkillAgent agent(small_cfg(), llm, store, std::move(tools));
        ReplyCapture rc;
        REQUIRE(agent.handle(make_deliver(
                                 "sid", "only alert me about iran war when it's info"),
                             rc.channel()));
        auto args = nlohmann::json::parse(nw->seen[0]);
        REQUIRE(args["severity_min"] == "info");
    }
}

TEST_CASE("skill_agent: news_watch bypass - list tolerates a null severity floor",
          "[skill_agent][news_watch]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    auto store = std::make_shared<ConversationStore>();
    auto nw = std::make_shared<NewsWatchStub>();
    nw->list_json =
        R"({"ok":true,"action":"list","count":1,"watches":[)"
        R"({"watch_id":"w1","session_id":"sid","subject":"iran war",)"
        R"("keywords":["iran"],"severity_min":null}]})"; // no floor
    std::vector<std::shared_ptr<AgentTool>> tools = {nw};
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));
    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver("sid", "list my watches"), rc.channel()));
    REQUIRE(rc.seen[0].text.find("iran war") != std::string::npos);
    REQUIRE(rc.seen[0].text.find("any severity") != std::string::npos);
}

TEST_CASE("skill_agent: news_watch bypass strips 'news about' filler from subject",
          "[skill_agent][news_watch]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    auto store = std::make_shared<ConversationStore>();
    auto nw = std::make_shared<NewsWatchStub>();
    std::vector<std::shared_ptr<AgentTool>> tools = {nw};
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture rc;
    REQUIRE(agent.handle(make_deliver(
                             "sid", "notify me about important news regarding us iran war"),
                         rc.channel()));
    REQUIRE(nw->seen.size() == 1);
    auto args = nlohmann::json::parse(nw->seen[0]);
    REQUIRE(args["action"] == "add");
    REQUIRE(args["subject"] == "us iran war");  // filler run stripped
    REQUIRE(args["severity_min"] == "warning"); // "important" → warning
}

TEST_CASE("skill_agent: news_watch bypass ignores genuine questions",
          "[skill_agent][news_watch]")
{
    auto llm = std::make_shared<ScriptedLlm>();
    // Two info-seeking phrasings that must NOT be hijacked as subscriptions.
    llm->script.push_back(ok_text("Here's the latest."));
    llm->script.push_back(ok_text("The Iran war is ongoing."));
    auto store = std::make_shared<ConversationStore>();
    auto nw = std::make_shared<NewsWatchStub>();
    std::vector<std::shared_ptr<AgentTool>> tools = {nw};
    SkillAgent agent(small_cfg(), llm, store, std::move(tools));

    ReplyCapture q1;
    REQUIRE(agent.handle(
        make_deliver("sid", "what's the latest on the iran war?"), q1.channel()));
    ReplyCapture q2;
    REQUIRE(agent.handle(
        make_deliver("sid", "tell me about the iran war"), q2.channel()));

    REQUIRE(nw->seen.empty()); // neither triggered the bypass
    REQUIRE(llm->requests.size() == 2);
    REQUIRE(q1.seen[0].text == "Here's the latest.");
    REQUIRE(q2.seen[0].text == "The Iran war is ongoing.");
}
