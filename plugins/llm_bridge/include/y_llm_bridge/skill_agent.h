// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillAgent — the `/agent` skill: chat with tool use.
//
// Wire shape: peer sends "/agent <question>", or — once /agent has
// been used at least once on a session and the bridge is the primary
// plugin — plain text continues the conversation. Either way the
// agent:
//   1. Pulls stored conversation history for the session.
//   2. Builds [system + history + new user] and advertises every
//      configured AgentTool to the model.
//   3. Calls LlmClient::chat_completion.
//   4. If the response carries tool_calls, executes each tool
//      (synchronously, in order), appends a role="tool" message per
//      call, and re-calls the model. Up to cfg.max_iterations rounds.
//   5. On the final iteration (max_iterations reached) the agent sets
//      tool_choice="none" so the model is forced to produce a final
//      natural-language answer instead of looping forever.
//   6. Sends one ReplyText with the assistant's final content.
//   7. Persists only the user turn + the final assistant turn to
//      history. Intermediate tool round-trips stay out of long-term
//      history (they're stateless lookups; replaying them would
//      double-charge tokens on the next turn without any benefit).
//
// Why a separate skill (not part of /chat): the agent loop changes
// timing characteristics (multiple HTTP round-trips per peer message),
// so it deserves its own descriptor + per-skill enable flag. /chat
// stays purely conversational, with no tool surface.
//
// Threading: each session is dispatched on its own lane thread
// (PluginClient guarantee). Multiple sessions may run concurrently
// inside this skill — all member state is either const after
// construction or held by thread-safe shared_ptrs.
#pragma once

#include "y_llm_bridge/agent_tool.h"
#include "y_llm_bridge/config.h"
#include "y_llm_bridge/conversation_store.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/skill.h"

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace y_llm_bridge
{
    class SkillAgent final : public Skill
    {
    public:
        // tools may be empty — the agent then degrades to a pure chat
        // loop. Useful for environments where web_search isn't configured
        // (no SearXNG instance reachable).
        //
        // command_name / description / args_help let one SkillAgent class back
        // more than one slash command. The bridge registers "/agent" statically
        // and creates one instance per healthy MCP server (for example "/news").
        // Defaults preserve the original "/agent" identity so existing call
        // sites and tests keep compiling unchanged.
        SkillAgent(AgentSkillConfig cfg,
                   std::shared_ptr<LlmClient> llm,
                   std::shared_ptr<ConversationStore> store,
                   std::vector<std::shared_ptr<AgentTool>> tools,
                   std::string command_name = "agent",
                   std::string description =
                       "Tool-using chat agent (web search + fetch)",
                   std::string args_help =
                       "/agent <question>");

        std::string name() const override { return command_name_; }
        std::string description() const override { return description_; }
        std::string args_help() const override { return args_help_; }

        agent::plugin::Skill descriptor() const override
        {
            auto s = Skill::descriptor();
            s.needs_text = true;
            s.needs_session_history = true;
            s.capabilities.emplace_back(
                "model", llm_ ? llm_->config().default_model : std::string{});
            // Comma-joined tool names so the daemon's /help can show what
            // the agent is wired against.
            std::string tool_list;
            for (const auto &t : tools_)
            {
                if (!t)
                    continue;
                if (!tool_list.empty())
                    tool_list.push_back(',');
                tool_list.append(t->name());
            }
            s.capabilities.emplace_back("tools", tool_list);
            return s;
        }

        bool handle(const agent::plugin::DeliverEvent &d,
                    const ReplyChannel &out) override;

    private:
        // Find the matching AgentTool for a tool_call name. Returns
        // nullptr if no tool is configured under that name.
        AgentTool *find_tool(const std::string &name) const;

        // Build the ToolDef list once per request (cheap, just copies
        // names + descriptions + schemas out of tools_).
        std::vector<ToolDef> build_tool_defs() const;

        // Outcome of a command handled directly — see
        // try_direct_watch_on_approve() in skill_agent.cpp.
        struct BypassOutcome
        {
            std::string user_text;    // sent as the visible chat reply
            std::string history_text; // stored in ConversationStore so the
                                      // LLM sees what happened next turn
        };

        // Record the approval or cancellation before any network calls. Lookup
        // and consumption share a lock so a pending watch can be claimed once.
        std::string claim_watch_approval(const std::string &session_id,
                                         const std::string &prompt,
                                         const std::string &token) const;

        // Invoke only the recorded arguments for a pending watch in this session.
        std::optional<BypassOutcome> try_direct_watch_on_approve(
            const std::string &session_id,
            const std::string &prompt,
            const std::string &token) const;

        // /unwatch bypass. Returns a value when the prompt is
        // "/unwatch <watch_id>" AND vault_unwatch is available. Calls
        // vault_unwatch directly (no LLM round-trip) so the user can
        // cancel an active watch with one tap on the iOS approval button
        // without burning an LLM turn. Returns std::nullopt on any miss —
        // caller falls through to the regular LLM path.
        std::optional<BypassOutcome> try_direct_unwatch(
            const std::string &session_id,
            const std::string &prompt) const;

        // /unwatchall bypass. Returns a value when the prompt is
        // exactly "/unwatchall" AND both vault_watches and vault_unwatch are
        // available. Lists active watches for the current session, then
        // cancels each one directly without an LLM round-trip.
        std::optional<BypassOutcome> try_direct_unwatch_all(
            const std::string &session_id,
            const std::string &prompt) const;

        // Alert-subscription bypass (only fires when an `alert_sessions` tool is
        // registered, i.e. on an alert-enabled MCP skill). Two deterministic forms,
        // directly with no LLM round-trip:
        //   * whole-message natural phrasings — "subscribe (to alerts)",
        //     "unsubscribe", "enable/disable alerts", "start/stop alerts",
        //     "alerts on/off", … — mapped to add/remove on the CURRENT session;
        //   * the explicit command "alert_sessions [list|add|remove|set|clear]
        //     [ids…]" (bare "alert_sessions" lists; add/remove without ids act
        //     on the current session).
        // Anything fuzzier returns std::nullopt and falls through to the LLM,
        // which has the same tool in its catalogue.
        std::optional<BypassOutcome> try_direct_alert_subscription(
            const std::string &session_id,
            const std::string &prompt) const;

        // Subject-watch bypass (only fires when a `news_watch` tool is registered,
        // i.e. on the ynews MCP skill). Maps whole-message natural phrasings to
        // news_watch add/remove/list with no LLM round-trip — the same reliability
        // fix the alert_sessions/vault bypasses apply, since a small local model
        // often fails to emit the tool_call for a one-line "watch X" intent:
        //   * add    — "send [critical] alerts about <subject>", "alert me about
        //     <subject>", "watch/follow/track <subject>", "notify me about
        //     <subject>", … (a leading severity word sets severity_min);
        //   * remove — "stop alerts about <subject>", "unwatch <subject>",
        //     "stop watching <subject>" (resolved to watch ids via a list call);
        //   * list   — "list my watches", "what am I watching", "show my alerts".
        // Anything fuzzier returns std::nullopt and falls through to the LLM, which
        // has news_watch in its catalogue.
        std::optional<BypassOutcome> try_direct_news_watch(
            const std::string &session_id,
            const std::string &prompt) const;

        AgentSkillConfig cfg_;
        std::shared_ptr<LlmClient> llm_;
        std::shared_ptr<ConversationStore> store_;
        mutable std::mutex approval_mu_;
        std::vector<std::shared_ptr<AgentTool>> tools_;
        std::string command_name_;
        std::string description_;
        std::string args_help_;
    };

} // namespace y_llm_bridge
