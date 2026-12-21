// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// AlertSessionsTool — lets the operator manage proactive-alert recipients
// from a Y conversation ("add this chat to network alerts", "stop alerting
// my tablet", "who gets alerts?").
//
// The tool NEVER touches the config file or the pump's internals directly:
// every authorized mutation goes through NetAlertPump's thread-safe runtime accessors
// (set_session_ids / add_session / remove_session), so the bridge remains
// the single owner of the recipient list and the pump's worker thread sees
// changes atomically. add/set may only select recipients already authorized in
// that endpoint's startup `mcp.servers[].alert_session_ids`; config changes
// require a bridge restart.
//
// Session-id handling: ids are the daemon's 32-lowercase-hex session ids
// (wire format is load-bearing; see agent/README.md). The literal id
// "current" refers to the session the conversation is running on — the
// SkillAgent lane supplies it via invoke_for_session, so the model never
// needs to know (or guess) a raw session id to say "alert me here".
#pragma once

#include "y_llm_bridge/agent_tool.h"

#include <memory>
#include <string>

namespace y_llm_bridge
{
    class NetAlertPump;

    class AlertSessionsTool final : public AgentTool
    {
    public:
        explicit AlertSessionsTool(std::shared_ptr<NetAlertPump> pump);

        std::string name() const override { return "alert_sessions"; }
        std::string description() const override
        {
            return "Manage which paired Y sessions receive this server's proactive "
                   "alerts. Actions: list (show recipients), add / remove one or "
                   "more session ids, set (replace the whole list), clear (stop "
                   "all proactive alerts). Use the id 'current' for the session "
                   "this conversation is on.";
        }
        std::string parameters_schema_json() const override;

        // Nullary/plain form — works for list/clear and explicit-id edits, but
        // cannot resolve "current". The SkillAgent lane normally calls
        // invoke_for_session, which can.
        ToolResult invoke(const std::string &arguments_json) override;
        ToolResult invoke_for_session(const std::string &session_id,
                                      const std::string &arguments_json) override;

    private:
        std::shared_ptr<NetAlertPump> pump_;
    };

} // namespace y_llm_bridge
