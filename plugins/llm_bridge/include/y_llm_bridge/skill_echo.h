// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Echo skill — a test stub. Registers as "/echo" and replies with the
// arguments verbatim.
//
// It exists so the tests can prove the plugin protocol works end-to-end
// (Register → Deliver → ReplyText) without bringing up an LLM server. The
// bridge binary never registers it.
#pragma once

#include "y_llm_bridge/skill.h"

namespace y_llm_bridge
{
    class SkillEcho final : public Skill
    {
    public:
        std::string name() const override { return "echo"; }
        std::string description() const override { return "Echo back the input (debug skill)"; }
        std::string args_help() const override { return "/echo <text>"; }

        bool handle(const agent::plugin::DeliverEvent &d,
                    const ReplyChannel &out) override;
    };
} // namespace y_llm_bridge
