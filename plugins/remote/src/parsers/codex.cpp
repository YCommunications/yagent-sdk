// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Codex CLI. An approval, a numbered question or a list popup replaces the
// composer and takes a single digit immediately. The footer distinguishes a
// waiting menu from the same text in a reply, or the notes editor opened with
// Tab.
//
// Newer models also ask without waiting (request_user_input_async): the
// questions are printed in the transcript, the composer stays, and the answer
// is the next message.
#include "parser.h"
#include "common.h"
#include "screen.h"

#include <algorithm>
#include <regex>

namespace yrun
{
    namespace
    {
        // Keep the text guard up even when the action or the options are
        // clipped. A menu without keys gets a notice instead of a card.
        DetectedPrompt review_locally()
        {
            DetectedPrompt p;
            p.kind = "menu";
            p.question = "Review the full Codex menu on the computer.";
            set_prompt_signature(p);
            return p;
        }

        bool complete_approval(const DetectedPrompt &p)
        {
            // Codex can leave the Yes row on screen while hiding the entire
            // command behind "[… N lines] ... view all", or cut off the No row.
            if (!p.labels.front().starts_with("Yes,") || !p.labels.back().starts_with("No,") ||
                !(p.labels.back().ends_with("(esc)") || p.labels.back().ends_with("(d)")))
                return false;
            bool target = p.question.starts_with("Do you want to approve network access to ");
            for (const auto &line : p.detail)
            {
                if (line.starts_with("[…") || line.starts_with("[...") || line == "Destination: unavailable")
                    return false;
                if (p.question == "Would you like to run the following command?")
                    target |= line.starts_with("$ ");
                else if (p.question == "Would you like to make the following edits?")
                    target |= line.starts_with("Destination: ");
                else if (p.question == "Would you like to grant these permissions?")
                    target |= line.starts_with("Permission rule: ");
            }
            return target;
        }

        int indent(const std::string &row)
        {
            const auto at = row.find_first_not_of(' ');
            return at == std::string::npos ? 0 : static_cast<int>(at);
        }

        // "  › 2. Red" — the marker is the highlighted row's.
        const std::regex &item_row()
        {
            static const std::regex re("^ *(?:› *)?([0-9]{1,2})\\. +(?=\\S)");
            return re;
        }

        // Codex draws the descriptions in a second column and wraps them
        // there. Take them out of `rows`, one per item, leaving the labels.
        std::vector<std::string> take_descriptions(std::vector<std::string> &rows)
        {
            std::vector<std::string> out, left;
            int column = -1;
            for (auto &row : rows)
            {
                std::smatch m;
                if (std::regex_search(row, m, item_row()))
                {
                    out.emplace_back();
                    const auto gap = row.find("  ", static_cast<std::size_t>(m.length()));
                    const auto text = gap == std::string::npos ? gap : row.find_first_not_of(' ', gap);
                    if (text != std::string::npos)
                    {
                        column = display_width(row.substr(0, text));
                        out.back() = trim(row.substr(text));
                        row.resize(gap);
                    }
                }
                else if (!out.empty() && column > 0 && !trim(row).empty() && indent(row) == column)
                {
                    out.back() += (out.back().empty() ? "" : " ") + trim(row);
                    continue;
                }
                left.push_back(std::move(row));
            }
            rows = std::move(left);
            return out;
        }

        // A numbered menu with its descriptions, or nothing when it is not
        // all there.
        std::optional<DetectedPrompt> described_menu(std::vector<std::string> rows, const ScreenScan &scan,
                                                     const AskRules &rules)
        {
            auto descriptions = take_descriptions(rows);
            auto p = parse_menu({rows, -1, scan.backgrounds}, rules);
            if (!p || p->panel || p->labels.size() < 2 || p->labels.size() > 9 ||
                p->labels.size() != descriptions.size())
                return std::nullopt;
            p->descriptions = std::move(descriptions);
            return p;
        }

        // Codex's list popup: a title, perhaps a line under it, the choices.
        // /model, /permissions, "Implement this plan?", the offer to switch
        // models near a usage limit, and the form ⇧← opens for the questions
        // of a running turn. `end` is past the footer.
        std::optional<DetectedPrompt> list_popup(const ScreenScan &scan, std::size_t end, const AskRules &rules)
        {
            std::size_t first = end;
            bool numbered = false;
            for (std::size_t i = end; i-- > 0 && first == end;)
            {
                std::smatch m;
                if (!std::regex_search(scan.rows[i], m, item_row()))
                    continue;
                numbered = true;
                if (m[1].str() == "1")
                    first = i;
            }
            if (!numbered)
                return std::nullopt; // a picker with a search field: it takes text
            if (first == end)
                return review_locally(); // scrolled past its first choices
            std::size_t start = first;
            while (start && trim(scan.rows[start - 1]).empty())
                --start;
            while (start && !trim(scan.rows[start - 1]).empty())
                --start;
            std::vector<std::string> rows;
            bool more = false;
            for (std::size_t i = start; i < end; ++i)
            {
                const std::string text = trim(scan.rows[i]);
                // What the agent may run or open is decided on the computer.
                const std::string l = lower(text);
                if (l.find("trust") != std::string::npos || l.find("hooks") != std::string::npos)
                    return review_locally();
                if (text == "↓")
                    more = true;
                else if (!text.starts_with("Dismissing in ")) // a countdown is not part of the question
                    rows.push_back(scan.rows[i]);
            }
            AskRules any = rules;
            any.menu.question = "\\S"; // the line nearest to the choices
            auto p = described_menu(std::move(rows), scan, any);
            if (!p)
                return review_locally();
            // Its text field can only be used on the computer. A message
            // answers these questions too.
            if (p->labels.back() == "Other")
            {
                p->labels.pop_back();
                p->descriptions.pop_back();
            }
            if (more)
                p->detail.push_back("More choices are on the computer.");
            set_prompt_signature(*p);
            return p;
        }

        // The same message: whole, or cut with "…" while it is pinned.
        bool same_message(std::string a, std::string b)
        {
            for (auto *s : {&a, &b})
            {
                if (s->ends_with("…"))
                    s->resize(s->size() - std::string("…").size());
            }
            return !a.empty() && !b.empty() && (a.starts_with(b) || b.starts_with(a));
        }

        bool composer_edge(const std::string &row)
        {
            static const std::string dash = "─";
            if (row.size() < 20 * dash.size() || row.size() % dash.size())
                return false;
            for (std::size_t i = 0; i < row.size(); i += dash.size())
            {
                if (row.compare(i, dash.size(), dash) != 0)
                    return false;
            }
            return true;
        }

        // The questions printed after the last user message, while the composer
        // is there to answer them:
        //
        //   ? Which size do you want?
        //
        //     • Small
        //     • Large
        //
        // Only Codex writes in the first column. What the model says is
        // indented, so it cannot look like this.
        std::optional<DetectedPrompt> open_questions(const ScreenScan &scan)
        {
            const auto &rows = scan.rows;
            int top = -1; // the composer's upper edge
            for (int i = static_cast<int>(rows.size()) - 1, edges = 0; i >= 0 && edges < 2; --i)
            {
                if (composer_edge(rows[static_cast<std::size_t>(i)]) && ++edges == 2)
                    top = i;
            }
            if (top < 1 || !rows[static_cast<std::size_t>(top) + 1].starts_with("›"))
                return std::nullopt;
            const DetectedPrompt *open = scan.open && scan.open->kind == "questions" ? scan.open : nullptr;
            // Scrolled back ("↓ Back to bottom"): the newest rows are hidden.
            if (trim(rows[static_cast<std::size_t>(top) - 1]).starts_with("↓ "))
                return open ? std::optional(*open) : std::nullopt;
            int user = -1;
            for (int i = 0; i < top; ++i)
            {
                if (rows[static_cast<std::size_t>(i)].starts_with("› "))
                    user = i;
            }
            if (user < 0)
                return std::nullopt;

            std::vector<OpenQuestion> found;
            std::size_t total = 0;
            for (int i = user + 1; i < top; ++i)
            {
                // Above the composer while the turn runs.
                static const std::regex waiting("^  \\? ([0-9]{1,3}) questions?$");
                std::smatch m;
                if (std::regex_match(rows[static_cast<std::size_t>(i)], m, waiting))
                    total = static_cast<std::size_t>(std::stoi(m[1].str()));
                if (!rows[static_cast<std::size_t>(i)].starts_with("? "))
                    continue;
                OpenQuestion q;
                q.title = trim(rows[static_cast<std::size_t>(i)].substr(2));
                bool blank = false;
                for (int k = i + 1; k < top; ++k)
                {
                    const std::string &row = rows[static_cast<std::size_t>(k)];
                    const std::string text = trim(row);
                    if (text.empty())
                    {
                        blank = true;
                        continue;
                    }
                    static const std::string bullet = "• ";
                    if (indent(row) == 2 && text.starts_with(bullet))
                        q.options.push_back(trim(text.substr(bullet.size())));
                    else if (!q.options.empty() && !blank && indent(row) > 2)
                        q.options.back() += " " + text; // wrapped
                    else if (q.options.empty() && indent(row) == 2 && !text.starts_with("Worked for ") &&
                             text.find(" background terminal") == std::string::npos)
                        q.title += " " + text;
                    else
                        break;
                    blank = false;
                }
                found.push_back(std::move(q));
            }

            DetectedPrompt p;
            p.kind = "questions";
            p.asked_after = rows[static_cast<std::size_t>(user)];
            // Once the last message is pinned to the top row, what followed it
            // may have scrolled away: add what is new to what was open.
            if (open && same_message(open->asked_after, p.asked_after))
            {
                p.asked_after = open->asked_after;
                if (user == 0)
                {
                    const auto &before = open->questions;
                    std::size_t n = std::min(before.size(), found.size());
                    while (n && !std::equal(found.begin(), found.begin() + static_cast<std::ptrdiff_t>(n),
                                            before.end() - static_cast<std::ptrdiff_t>(n)))
                        --n;
                    if (n == found.size())
                        return *open;
                    found.erase(found.begin(), found.begin() + static_cast<std::ptrdiff_t>(n));
                    found.insert(found.begin(), before.begin(), before.end());
                }
            }
            if (found.empty())
                return std::nullopt;
            if (total > found.size())
                p.detail.push_back("Earlier questions are above the top of the screen (" +
                                   std::to_string(total - found.size()) + ").");
            else if (user == 0 && rows[1].starts_with("  • "))
                p.detail.push_back("There may be earlier questions above the top of the screen.");
            p.question = found.front().title;
            p.questions = std::move(found);
            p.signature = p.kind + "\x1f" + p.asked_after;
            for (const auto &q : p.questions)
            {
                p.signature += "\x1f" + q.title;
                for (const auto &o : q.options)
                    p.signature += "\x1e" + o;
            }
            return p;
        }

        class CodexParser : public PromptParser
        {
        public:
            const char *name() const override { return "codex"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                if (!rules.menu.enabled)
                    return std::nullopt;
                std::size_t end = scan.rows.size();
                while (end && (trim(scan.rows[end - 1]).empty() ||
                               trim(scan.rows[end - 1]).starts_with("Dismissing in ")))
                    --end;
                if (!end)
                    return std::nullopt;
                // The footer can wrap at narrow terminal widths.
                static const std::regex list_footer(
                    "^(enter [a-z]+ · esc [a-z]+|Press enter to (confirm|select) or esc to go back|"
                    "enter submit +⌃\\] skip +.*main prompt.*)$");
                std::string footer;
                bool approval = false, question = false;
                for (std::size_t n = 1; n <= 3 && n <= end; ++n)
                {
                    footer = trim(scan.rows[end - n]) + (footer.empty() ? "" : " " + footer);
                    // Folder trust is a local decision. A stray digit here
                    // would open the project before the composer is ready.
                    if (footer.starts_with("enter continue · esc back · ") && footer.ends_with(" quit"))
                        return review_locally();
                    if (std::regex_match(footer, list_footer))
                        return list_popup(scan, end - n, rules);
                    approval = footer == "Press enter to confirm or esc to cancel" ||
                               footer == "Press enter to confirm or esc to cancel or o to open thread";
                    question = footer.starts_with("tab to add notes | enter to submit ") &&
                               footer.ends_with("esc to interrupt");
                    if (approval || question)
                        break;
                }
                if (!approval && !question)
                    return open_questions(scan);

                // Start at the dialog header. Earlier output can include a
                // command or file name that doesn't belong to this approval.
                const std::regex header(rules.menu.question);
                std::size_t start = end;
                while (start && !std::regex_match(trim(scan.rows[start - 1]), header))
                    --start;
                if (!start)
                    return review_locally();
                const std::vector<std::string> rows(scan.rows.begin() + static_cast<std::ptrdiff_t>(start) - 1,
                                                    scan.rows.begin() + static_cast<std::ptrdiff_t>(end));
                auto p = question ? described_menu(rows, scan, rules)
                                  : parse_menu({rows, -1, scan.backgrounds}, rules);
                if (!p || p->labels.size() < 2 || p->labels.size() > 9 || p->panel ||
                    question != p->question.starts_with("Question "))
                    return review_locally();
                if (approval)
                {
                    if (!complete_approval(*p))
                        return review_locally();
                    // Even a change from "sleep 1s" to "sleep 5s" changes the
                    // action. The shared signature ignores ticking durations.
                    for (const auto &line : p->detail)
                        p->signature += "\x1f" + line;
                    return p;
                }

                // "Question 2/3 (2 unanswered)" precedes the actual question.
                // Preserve the position so identical questions stay distinct.
                if (p->detail.empty())
                    return review_locally();
                std::string title = p->question;
                p->question.clear();
                for (const auto &line : p->detail)
                    p->question += (p->question.empty() ? "" : " ") + line;
                p->detail = {title};
                set_prompt_signature(*p);
                return p;
            }
        };
    } // namespace

    void register_codex_parser() { register_prompt_parser(std::make_unique<CodexParser>()); }

} // namespace yrun
