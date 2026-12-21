// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// The "[y/N]" reader on its own. `line` includes it; aider names this one so
// a lettered prompt is a card and a numbered list in the transcript is not.
#include "parser.h"

namespace yrun
{
    namespace
    {
        class YesNoParser : public PromptParser
        {
        public:
            const char *name() const override { return "yes_no"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                return parse_yes_no(scan, rules);
            }
        };
    } // namespace

    void register_yes_no_parser() { register_prompt_parser(std::make_unique<YesNoParser>()); }

} // namespace yrun
