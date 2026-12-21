// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Claude Code's screen. Its known question layouts — a numbered menu under a
// question, checkboxes with Submit/Next, "Type something.", and a preview
// panel beside the options — are the shared menu reader fed by this profile's
// asks.menu rules (the ❯ mark, the checkbox marks, the text-option wording).
//
// A later Claude screen that those rules cannot describe belongs in
// claude_extensions below. Returning a prompt from there takes precedence;
// nullopt falls through to the menu reader. The wrapper, the card, and the
// other parsers stay as they are.
#include "parser.h"

namespace yrun
{
    namespace
    {
        std::optional<DetectedPrompt> claude_extensions(const ScreenScan &, const AskRules &)
        {
            return std::nullopt;
        }

        class ClaudeParser : public PromptParser
        {
        public:
            const char *name() const override { return "claude"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                if (auto extra = claude_extensions(scan, rules))
                    return extra;
                return parse_menu(scan, rules);
            }
        };
    } // namespace

    void register_claude_parser() { register_prompt_parser(std::make_unique<ClaudeParser>()); }

} // namespace yrun
