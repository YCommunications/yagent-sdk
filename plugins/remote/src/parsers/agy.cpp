// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Google Antigravity CLI (agy 1.6). A dialog replaces the input box:
//
//   Command                                  a title
//   ──────────────────────────────           a rule across the screen
//
//   Requesting permission for:
//      curl -sI https://example.com
//
//   Run this command?                        or "Question 1/2: Which color?"
//   > 1. Yes, run command                    > marks the selection
//     2. No, cancel                          "[ ]" / "[x]" in a multi-select
//
//     ↑/↓ Navigate · tab Amend               the keys
//   esc to cancel        ⚑ 1 needs you       the status row
//
// A number answers at once; in a multi-select it toggles, and Enter submits.
// "Write-in..." opens a field under the options ("Your answer:"), where a
// number is text. Esc closes it, but an Esc typed right before a number is
// read as one key with it, so only text answers then. Long labels wrap to the first column. A
// preview that does not fit is shortened. A file's ("… 31 more lines (f for
// full diff)") says so on its card. A command's ("⋯ (44 lines hidden)") is
// reviewed on the computer: the hidden part could do anything.
#include "parser.h"

#include "common.h"
#include "screen.h"

#include <cctype>
#include <regex>

namespace yrun
{
    namespace
    {
        const std::string kWriteIn = "Write-in...";

        DetectedPrompt local_review()
        {
            DetectedPrompt p;
            p.kind = "menu";
            p.question = "Review the full Antigravity prompt on the computer.";
            set_prompt_signature(p);
            return p;
        }

        std::string right_trimmed(std::string s)
        {
            s.erase(s.find_last_not_of(' ') + 1);
            return s;
        }

        // The rule under a dialog's title: the whole row, unlike the shorter
        // one above each message.
        bool full_rule(const std::string &row, int cols)
        {
            static const std::string dash = "─";
            const auto r = right_trimmed(row);
            for (std::size_t i = 0; i < r.size(); i += dash.size())
            {
                if (r.compare(i, dash.size(), dash) != 0)
                    return false;
            }
            return cols > 0 && r.size() == dash.size() * static_cast<std::size_t>(cols);
        }

        // "> 1. Yes" / "  2. No": the number, or 0. `label` is what follows.
        int option(const std::string &row, bool *selected, std::string *label)
        {
            if (row.size() < 6 || !(row.starts_with("> ") || row.starts_with("  ")) || row[2] < '1' || row[2] > '9' ||
                row[3] != '.' || row[4] != ' ')
                return 0;
            *selected = row[0] == '>';
            *label = trim(row.substr(5));
            return row[2] - '0';
        }

        std::optional<DetectedPrompt> dialog(const ScreenScan &scan)
        {
            const auto &rows = scan.rows;
            const int cols = screen_columns(scan);
            auto end = rows.size();
            auto skip_blank = [&]
            {
                while (end && trim(rows[end - 1]).empty())
                    --end;
            };
            skip_blank();
            // While a dialog waits, the status row says so.
            if (!end || !rows[end - 1].starts_with("esc to cancel"))
                return std::nullopt;
            --end;
            skip_blank();
            // The key hints wrap on a narrow terminal.
            std::size_t hint = end;
            while (hint && !trim(rows[hint - 1]).empty())
                --hint;
            if (hint == end)
                return std::nullopt;
            const auto keys = trim(rows[hint]);
            const bool field = keys.starts_with("enter Submit");
            if (!field && !keys.starts_with("↑/↓ Navigate"))
                return std::nullopt;

            // Up from the hints to option 1. The open field is between them.
            bool selected = false;
            std::string label;
            std::size_t first = hint;
            while (first && option(rows[first - 1], &selected, &label) != 1)
                --first;
            if (!first)
                return local_review();
            --first;
            DetectedPrompt p;
            p.kind = "menu";
            std::size_t at = first;
            for (; at < hint && !trim(rows[at]).empty(); ++at)
            {
                const int n = option(rows[at], &selected, &label);
                if (n == static_cast<int>(p.labels.size()) + 1)
                {
                    if (selected)
                        p.cursor = n - 1;
                    p.labels.push_back(label);
                }
                else if (rows[at][0] != ' ' && !p.labels.empty())
                    p.labels.back() += " " + trim(rows[at]);
                else
                    return local_review();
            }
            while (at < hint && trim(rows[at]).empty())
                ++at;
            if (p.labels.size() < 2 || p.cursor < 0 || field != (at < hint) ||
                (field && trim(rows[at]) != "Your answer:"))
                return local_review();

            // The question may wrap. A blank row follows it in a form.
            std::size_t below = first;
            while (below && trim(rows[below - 1]).empty())
                --below;
            std::size_t top = below;
            while (top && !trim(rows[top - 1]).empty())
                --top;
            for (auto i = top; i < below; ++i)
            {
                const auto line = trim(rows[i]);
                if (line != "shift+tab to auto-approve file edits")
                    p.question += (p.question.empty() ? "" : " ") + line;
            }
            // The dialog starts at its title. Without it on the screen, part
            // of what is being asked is not either.
            std::size_t rule = top;
            while (rule && !full_rule(rows[rule - 1], cols))
                --rule;
            if (p.question.empty() || rule < 2 || trim(rows[rule - 2]).empty() || rows[rule - 2][0] == ' ')
                return local_review();
            const auto title = trim(rows[rule - 2]);

            if (title == "Question")
            {
                static const std::regex head("^Question ([1-9][0-9]?)/([1-9][0-9]?): *");
                std::smatch m;
                if (!std::regex_search(p.question, m, head))
                    return local_review();
                if (m[2].str() != "1")
                {
                    p.active_tab = std::stoi(m[1].str()) - 1;
                    p.form = "Question/" + m[2].str();
                    p.detail.push_back("Question " + m[1].str() + " of " + m[2].str());
                }
                p.question = m.suffix().str();
                if (p.labels.back() == kWriteIn)
                    p.text_option = static_cast<int>(p.labels.size()) - 1;
                if (p.labels.front().starts_with("[ ] ") || p.labels.front().starts_with("[x] "))
                {
                    // Its write-in needs typed text: the card lists the others.
                    p.multi = p.digit_toggle = true;
                    p.submit_keys = {"\r"};
                    if (p.text_option >= 0)
                        p.labels.pop_back();
                    for (auto &l : p.labels)
                    {
                        const bool on = l.starts_with("[x] ");
                        if (!on && !l.starts_with("[ ] "))
                            return local_review();
                        p.checked.push_back(on);
                        l.erase(0, 4);
                    }
                }
                // On the write-in row with its field closed, Enter opens it
                // instead of submitting, and typed text would pick options.
                if (field != (p.text_option >= 0 && p.cursor == p.text_option))
                    return local_review();
                p.text_only = field;
            }
            else
            {
                const bool file = title == "Create file" || title == "Pending edit";
                bool cut = false;
                std::string more; // "31": lines of the file not shown
                for (auto i = rule; i < top; ++i)
                {
                    const auto line = trim(rows[i]);
                    if (line.empty() || line == "Requesting permission for:" ||
                        line == "shift+tab to auto-approve file edits")
                        continue;
                    static const std::regex hidden("^(?:… ([0-9]+) more lines?\\b|⋯ \\([0-9]+ lines? hidden\\))");
                    std::smatch m;
                    if (std::regex_search(line, m, hidden))
                    {
                        if (file && m[1].matched)
                        {
                            more = m[1].str();
                            continue;
                        }
                        cut = true;
                    }
                    // A path is cut at the edge without a mark. Its line
                    // counts ("+3 -1") come last.
                    static const std::regex counts(" [+-][0-9]+$");
                    if (p.detail.empty() && file)
                        cut = cut || !std::regex_search(line, counts);
                    p.detail.push_back(right_trimmed(rows[i]));
                }
                if (cut || p.detail.empty() || field)
                    return local_review();
                // Second, below the path: a phone folds a long preview.
                if (!more.empty())
                    p.detail.insert(p.detail.begin() + 1, "(shortened: " + more + " more lines are on the computer)");
            }
            for (std::size_t i = 0; !p.multi && i < p.labels.size(); ++i)
                p.keys.push_back(std::to_string(i + 1));
            set_prompt_signature(p);
            // Durations in a command ("sleep 5s") are part of the question.
            if (title != "Question")
            {
                for (const auto &line : p.detail)
                    p.signature += "\x1f" + line;
            }
            return p;
        }

        class AgyParser : public PromptParser
        {
        public:
            const char *name() const override { return "agy"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                return rules.menu.enabled ? dialog(scan) : std::nullopt;
            }
        };
    } // namespace

    void register_agy_parser() { register_prompt_parser(std::make_unique<AgyParser>()); }

} // namespace yrun
