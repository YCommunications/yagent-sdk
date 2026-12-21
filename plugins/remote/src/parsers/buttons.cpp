// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// A row of buttons side by side (crush's Allow / Allow for Session / Deny).
// OpenCode's permission row uses the same reader from the opencode parser.
#include "parser.h"

namespace yrun
{
    namespace
    {
        class ButtonsParser : public PromptParser
        {
        public:
            const char *name() const override { return "buttons"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                return parse_buttons(scan, rules);
            }
        };
    } // namespace

    void register_buttons_parser() { register_prompt_parser(std::make_unique<ButtonsParser>()); }
} // namespace yrun
