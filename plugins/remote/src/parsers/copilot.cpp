// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// GitHub Copilot CLI. Numbered approvals are boxed. The ask_user tool
// draws an unnumbered form between two rules, replacing the composer: one
// field at a time, each a card. A multi-select is toggled with Space.
#include "parser.h"

#include "common.h"
#include "screen.h"

namespace yrun
{
    namespace
    {
        DetectedPrompt local_review()
        {
            DetectedPrompt p;
            p.kind = "menu";
            p.question = "Review the full Copilot prompt on the computer.";
            set_prompt_signature(p);
            return p;
        }

        DetectedPrompt approval(const ScreenScan &scan, const AskRules &rules, std::size_t footer)
        {
            // Disallow a paged preview even after scrolling to the bottom.
            // Also keep the folder-trust dialog and unknown menus local.
            if (scan.rows[footer].find("pgup/pgdn") != std::string::npos)
                return local_review();
            std::size_t top = footer;
            while (top && !trim(scan.rows[top - 1]).starts_with("╭─"))
                --top;
            if (!top)
                return local_review();
            const std::vector<std::string> rows(scan.rows.begin() + top, scan.rows.begin() + footer);
            auto p = parse_menu({rows, -1, scan.backgrounds}, rules);
            if (!p || p->panel || p->labels.size() < 2 || p->labels.size() > 9 ||
                p->labels.front() != "Yes" || !p->labels.back().starts_with("No, and tell Copilot") ||
                !p->labels.back().ends_with("(Esc to stop)"))
                return local_review();

            // Include the real command or diff, with the model's description
            // separately above it. A missing or incomplete preview is unsafe.
            const bool command = p->question == "Do you want to run this command?";
            bool found = false, in_box = false, complete = false;
            p->detail.clear();
            for (const auto &row : rows)
            {
                auto line = trim(row);
                // Strip only the outer frame. phone_row() would collapse
                // the inner command box and the divider to the same rule.
                if (!line.starts_with("│") || !line.ends_with("│") || line.size() < 6)
                    return local_review();
                line = trim(line.substr(3, line.size() - 6));
                if (line == p->question)
                    break;
                if (line.empty() || line.starts_with("──"))
                    continue;
                if (line.find("more lines ") != std::string::npos || line.find("…") != std::string::npos)
                    return local_review();
                if (command)
                {
                    if (line.starts_with("╭─"))
                    {
                        in_box = true;
                        continue;
                    }
                    if (in_box && line.starts_with("╰─"))
                    {
                        complete = true;
                        in_box = false;
                        continue;
                    }
                    if (in_box)
                    {
                        if (!line.starts_with("│") || !line.ends_with("│") || line.size() < 6)
                            return local_review();
                        line = trim(line.substr(3, line.size() - 6));
                        found |= !line.empty();
                    }
                }
                p->detail.push_back(line);
            }
            if ((command && (!found || !complete || in_box)) || (!command && p->detail.size() < 2))
                return local_review();

            // Yes choices act immediately. The No digit opens a feedback
            // field, so use the advertised cancellation key for rejection.
            for (std::size_t i = 0; i + 1 < p->labels.size(); ++i)
                p->keys.push_back(std::to_string(i + 1));
            p->keys.emplace_back("\x1b");
            p->labels.back() = "No, stop (Esc)";
            set_prompt_signature(*p);
            // Durations in a command are significant even when they look
            // like spinner text to the shared signature code.
            for (const auto &line : p->detail)
                p->signature += "\x1f" + line;
            return *p;
        }

        // One field of the form at a time: its title ("Title:" on a choice),
        // the schema's description if any, then its options or input box.
        DetectedPrompt question(const ScreenScan &scan, std::size_t footer, bool editor)
        {
            const auto &rows = scan.rows;
            std::size_t start = footer;
            while (start && trim(rows[start - 1]) != "Copilot needs information.")
                --start;
            if (!start)
                return local_review();
            const auto hint = trim(phone_row(rows[footer]));
            DetectedPrompt p;
            std::size_t field = footer;
            while (field > start && trim(rows[field - 1]).empty())
                --field;
            if (hint.starts_with("enter accept"))
            {
                // A free-text field has an input box below its title.
                if (field < start + 4 || !is_rule_row(phone_row(rows[field - 1])) ||
                    !trim(rows[field - 2]).starts_with("❯") || !is_rule_row(phone_row(rows[field - 3])))
                    return local_review();
                field -= 3;
                p.kind = "text";
            }
            else
            {
                // Work up from the footer. The label column has two spaces
                // in place of the cursor on unselected rows; a single choice
                // marks its earlier answer "✓ " there. A multi-select draws a
                // checkbox after that column, "•" or "✓": Space toggles the
                // highlighted option, Enter accepts the field.
                p.kind = "menu";
                p.multi = hint.find("space toggle") != std::string::npos;
                const std::string arrow = "❯ ", tick = "✓ ", dot = "• ";
                const auto end = field;
                while (field > start && (rows[field - 1].starts_with("   ") ||
                                         trim(rows[field - 1]).starts_with(arrow) ||
                                         (!p.multi && trim(rows[field - 1]).starts_with(tick))))
                    --field;
                for (auto i = field; i < end; ++i)
                {
                    auto label = trim(rows[i]);
                    const auto row = static_cast<int>(p.labels.size());
                    if (label.starts_with(arrow))
                    {
                        if (p.cursor >= 0)
                            return local_review();
                        p.cursor = row;
                        label.erase(0, arrow.size());
                    }
                    else if (!p.multi && label.starts_with(tick))
                        label.erase(0, tick.size());
                    const bool on = p.multi && label.starts_with(tick);
                    if (p.multi && !on && !label.starts_with(dot))
                        return local_review();
                    if (p.multi)
                        label.erase(0, (on ? tick : dot).size());
                    if (label.empty())
                        return local_review();
                    if (label == "Other (type your answer)" || label == "Other (type your answer below)" ||
                        (p.multi && label.starts_with("Other: ")))
                    {
                        p.text_option = row;
                        // A multi-select's Other is its last row, no checkbox
                        // of the card: the phone's choices leave it as it is.
                        if (p.multi)
                        {
                            if (i + 1 != end)
                                return local_review();
                            continue;
                        }
                        p.text_opens_on_move = true;
                        label = "Other (type your answer)";
                    }
                    p.labels.push_back(label);
                    if (p.multi)
                        p.checked.push_back(on);
                }
                // The cursor reaching Other opens its editor, where phone text
                // goes. A multi-select's empty answer closes it and leaves the
                // cursor there: typed text would be lost and Enter accept.
                const bool on_other = p.cursor >= 0 && p.cursor == p.text_option;
                if (p.cursor < 0 || p.labels.size() < (p.multi ? 1u : 2u) || editor != on_other)
                    return local_review();
                if (p.multi)
                {
                    // Enter on any option row accepts the selection; on Other
                    // it would submit the editor. Up from Other closes it.
                    p.submit = static_cast<int>(p.labels.size()) - 1;
                    p.toggle_keys = " ";
                }
            }
            // The title starts after a blank row (below the message and the
            // tab row). A choice's ends with ':' and may wrap. What follows
            // it is the description: context for the card.
            auto first = field;
            while (first > start && !trim(rows[first - 1]).empty())
                --first;
            if (first == field)
                return local_review();
            auto last = first;
            if (p.kind == "menu")
            {
                while (last + 1 < field && !trim(rows[last]).ends_with(':'))
                    ++last;
                if (!trim(rows[last]).ends_with(':'))
                    last = first;
            }
            for (auto i = first; i <= last; ++i)
                p.question += (i == first ? "" : " ") + trim(rows[i]);
            if (p.question.ends_with(':'))
                p.question.pop_back();
            if (p.question.empty())
                return local_review();
            for (auto i = start; i < field; ++i)
            {
                const auto line = trim(rows[i]);
                if (!line.empty() && (i < first || i > last))
                    p.detail.push_back(line);
            }
            set_prompt_signature(p);
            return p;
        }

        class CopilotParser : public PromptParser
        {
        public:
            const char *name() const override { return "copilot"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                const auto &rows = scan.rows;
                auto end = rows.size();
                while (end && trim(rows[end - 1]).empty())
                    --end;
                if (!rules.menu.enabled || end < 3 || !is_rule_row(phone_row(rows[end - 1])))
                    return std::nullopt;
                // Focusing "Other" adds a three-row editor below the footer.
                const bool editor = end >= 6 && trim(rows[end - 2]).starts_with("❯") &&
                                    is_rule_row(phone_row(rows[end - 3])) && is_rule_row(phone_row(rows[end - 4]));
                const auto footer = end - (editor ? 5 : 2);
                const auto hint = trim(phone_row(rows[footer]));
                if (!editor && hint.starts_with("↑/↓ to navigate") && hint.ends_with("esc to cancel"))
                    return approval(scan, rules, footer);
                if (hint.ends_with("ctrl+d decline · esc cancel"))
                    return question(scan, footer, editor);
                return std::nullopt;
            }
        };
    } // namespace

    void register_copilot_parser() { register_prompt_parser(std::make_unique<CopilotParser>()); }

} // namespace yrun
