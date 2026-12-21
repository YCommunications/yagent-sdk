// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillEcho — test stub. See include/y_llm_bridge/skill_echo.h.
#include "y_llm_bridge/skill_echo.h"

namespace y_llm_bridge
{
    bool SkillEcho::handle(const agent::plugin::DeliverEvent &d,
                           const ReplyChannel &out)
    {
        agent::plugin::ReplyTextRequest reply;
        reply.message_id = d.message_id;
        reply.session_id = d.session_id;
        // Prefer command_args (set by the daemon's router when the message
        // matches "/<name> <args>"). Falls back to the full body so a primary
        // binding that catches free text also echoes something useful.
        reply.text = d.command_args.empty() ? d.text : d.command_args;
        return out(reply);
    }
} // namespace y_llm_bridge
