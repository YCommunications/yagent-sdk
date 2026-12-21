// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Skill interface — the smallest unit a plugin process can advertise to
// the daemon. The bridge owns the dispatch loop (in PluginClient) and
// each registered Skill receives `handle()` for every Deliver routed to
// its `name`.
//
// Threading: PluginClient calls handle() from a per-session worker lane.
// Skills for the same session run serially; different sessions can run in
// parallel while the protocol thread continues to read frames and heartbeat.
#pragma once

#include "agent/plugin_proto.h"
#include "y_llm_bridge/llm_client.h"

#include <cctype>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace y_llm_bridge
{
    // Channel a Skill uses to ship its reply. Wraps PluginClient's outbound
    // path so the skill doesn't need to know about the socket or framing.
    // Returns true after the daemon accepts the reply and sends ReplyAck;
    // false on socket errors, daemon errors, or ack timeout.
    //
    // The reply text is size-checked against the protocol's 10 MiB
    // kMaxMessageBytes ceiling *inside* PluginClient::send_reply; skills
    // don't need to defend against it.
    using ReplyChannel = std::function<bool(const agent::plugin::ReplyTextRequest &)>;

    class Skill
    {
    public:
        virtual ~Skill() = default;

        // Bridge-side identifier — must match the slash-command name
        // advertised in Skill descriptor (without the leading "/").
        virtual std::string name() const = 0;

        // One-line description shown by the daemon's /help built-in.
        virtual std::string description() const = 0;

        // One-line usage; shown by /help <name>. May be empty.
        virtual std::string args_help() const { return {}; }

        // Build the protocol's Skill descriptor that the bridge sends inside
        // the Register frame. Default implementation populates name +
        // description + args_help; skills with extra advertised fields
        // (`needs_text`, capabilities map, etc.) override.
        virtual agent::plugin::Skill descriptor() const
        {
            agent::plugin::Skill s;
            s.name = name();
            s.description = description();
            s.args_help = args_help();
            return s;
        }

        // Called for every Deliver routed to this skill. The skill returns
        // true after dispatching its own reply via `out` (or after
        // deliberately ignoring the message); false to surface a "skill
        // could not handle" signal (currently unused — the bridge logs and
        // moves on either way).
        virtual bool handle(const agent::plugin::DeliverEvent &d, const ReplyChannel &out) = 0;
    };

    // Peer-visible copy that is NOT shared. /chat and /agent name the
    // unreachable server and ask the user to start it; the stateless skills
    // do not. /chat's timeout mentions a stuck model; the others do not.
    inline constexpr std::string_view kLlmUnreachableWithHint =
        "Sorry — the local language model isn't reachable right now. "
        "Please make sure the LLM server is running and try again.";
    inline constexpr std::string_view kLlmUnreachableShort =
        "Sorry — the local language model isn't reachable right now.";
    inline constexpr std::string_view kLlmTimeoutWithHint =
        "Sorry — the model took too long to respond (busy or stuck). "
        "Please try again in a moment.";
    inline constexpr std::string_view kLlmTimeoutShort =
        "Sorry — the model took too long to respond.";
    inline constexpr const char *kTruncationSuffix = "\n\n[output truncated]";
    inline constexpr std::string_view kLlmClientMissing =
        "Internal: llm_client not configured.";

    inline std::string trim_ascii(std::string s)
    {
        auto is_space = [](unsigned char c)
        { return std::isspace(c) != 0; };
        while (!s.empty() && is_space(static_cast<unsigned char>(s.front())))
        {
            s.erase(s.begin());
        }
        while (!s.empty() && is_space(static_cast<unsigned char>(s.back())))
        {
            s.pop_back();
        }
        return s;
    }

    // command_args when the daemon matched "/name <args>"; otherwise the body.
    inline std::string deliver_text(const agent::plugin::DeliverEvent &d)
    {
        if (!d.command_args.empty())
            return trim_ascii(d.command_args);
        return trim_ascii(d.text);
    }

    inline agent::plugin::ReplyTextRequest
    reply_for(const agent::plugin::DeliverEvent &d)
    {
        agent::plugin::ReplyTextRequest reply;
        reply.message_id = d.message_id;
        reply.session_id = d.session_id;
        return reply;
    }

    // history_turns counts user/assistant pairs. Round the drop up to an even
    // count so a pair is never split.
    inline void clip_paired_history(std::vector<ChatMessage> &history,
                                    int history_turns)
    {
        const int turns = history_turns < 0 ? 0 : history_turns;
        const std::size_t cap = static_cast<std::size_t>(turns) * 2u;
        if (history.size() <= cap)
            return;
        const std::size_t drop = history.size() - cap;
        const std::size_t aligned_drop = drop + (drop % 2);
        if (aligned_drop < history.size())
        {
            history.erase(history.begin(),
                          history.begin() +
                              static_cast<std::ptrdiff_t>(aligned_drop));
        }
        else
        {
            history.clear();
        }
    }

    inline std::string render_llm_error(const ChatCompletionResult &r,
                                        std::string_view unreachable,
                                        std::string_view timeout)
    {
        switch (r.status)
        {
        case ChatCompletionStatus::ServerUnreachable:
            return std::string(unreachable);
        case ChatCompletionStatus::ServerBusy:
            return "The model is busy serving other requests right now. "
                   "Please try again in a few seconds.";
        case ChatCompletionStatus::Timeout:
            return std::string(timeout);
        case ChatCompletionStatus::HttpError:
        {
            std::string msg = "Sorry — the model returned an error";
            if (r.http_status > 0)
                msg += " (HTTP " + std::to_string(r.http_status) + ")";
            if (!r.error_message.empty())
                msg += ": " + r.error_message;
            return msg;
        }
        case ChatCompletionStatus::MalformedResponse:
            return "Sorry — the model returned an unexpected response shape.";
        case ChatCompletionStatus::Internal:
        default:
            return std::string("Sorry — internal error") +
                   (r.error_message.empty() ? "." : ": " + r.error_message);
        }
    }

    // One ReplyText for a skill that does not keep conversation history.
    // The truncation suffix is peer-facing only; callers that store a turn
    // must persist res.content, not reply.text.
    inline bool reply_llm_result(const ReplyChannel &out,
                                 agent::plugin::ReplyTextRequest &reply,
                                 const ChatCompletionResult &res,
                                 std::string_view unreachable,
                                 std::string_view timeout)
    {
        if (res.status != ChatCompletionStatus::Ok &&
            res.status != ChatCompletionStatus::Truncated)
        {
            reply.text = render_llm_error(res, unreachable, timeout);
            return out(reply);
        }
        reply.text = res.content;
        if (res.status == ChatCompletionStatus::Truncated)
            reply.text.append(kTruncationSuffix);
        return out(reply);
    }
} // namespace y_llm_bridge
