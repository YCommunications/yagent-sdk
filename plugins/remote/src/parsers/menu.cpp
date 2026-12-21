// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Numbered and marked menus (qwen's "› 1. Yes", goose's "● Allow / ○ Deny").
// Claude uses the same reader through the claude parser, with its own rules.
#include "parser.h"

namespace yrun
{
    namespace
    {
        class MenuParser : public PromptParser
        {
        public:
            const char *name() const override { return "menu"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                return parse_menu(scan, rules);
            }
        };
    } // namespace

    void register_menu_parser() { register_prompt_parser(std::make_unique<MenuParser>()); }

} // namespace yrun
