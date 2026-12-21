// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// OpenCode's question dialog, then its permission buttons.
//
// The permission row (Allow once / Allow always / Reject, then Confirm /
// Cancel) is the shared buttons reader: the profile lists those labels and
// the highlight is a background colour.
//
// The question tool is a different screen. Options are numbered ("1. …"),
// a description sits on the next line, "Type your own answer" takes typed
// text, and a multi-select shows "[ ]" / "[✓]" plus a Confirm tab. Nothing
// there is a ❯ mark or a row of known button labels, so the menu and buttons
// readers abstain. The footer ("enter submit|toggle|confirm" and "esc") is
// what makes the dialog a prompt rather than a numbered list in the chat.
//
// Keys follow the TUI: a digit selects that option (and, for one question
// that is not multi-select, submits it). Multi-select digits toggle, then
// Right moves to the next tab: with this question and Confirm only, Right
// and Enter submit; with more questions, the next tab is its own card. The
// Review step is Submit / Dismiss (Enter / Esc). The tab labels are the
// form's identity: moving between its tabs does not withdraw cards.
#include "parser.h"

#include "common.h"
#include "screen.h"

#include <cctype>

namespace yrun
{
    namespace
    {
        struct Opt
        {
            int row = 0;
            int number = 0;
            int lead = 0;
            std::string label;
            std::string description;
        };

        int leading_spaces(const std::string &s)
        {
            int n = 0;
            while (static_cast<std::size_t>(n) < s.size() && s[static_cast<std::size_t>(n)] == ' ')
                ++n;
            return n;
        }

        bool hint_row(const std::string &row, std::string *action)
        {
            const std::string t = trim(row);
            if (t.size() > 120 || t.find("esc") == std::string::npos)
                return false;
            const auto enter = t.find("enter ");
            if (enter == std::string::npos)
                return false;
            const std::string rest = t.substr(enter + 6);
            for (const char *word : {"submit", "toggle", "confirm"})
            {
                if (rest.rfind(word, 0) == 0)
                {
                    if (action)
                        *action = word;
                    return true;
                }
            }
            return false;
        }

        bool parse_item(const std::string &row, Opt *item)
        {
            const int lead = leading_spaces(row);
            if (static_cast<std::size_t>(lead) >= row.size())
                return false;
            const char digit = row[static_cast<std::size_t>(lead)];
            if (digit < '1' || digit > '9')
                return false;
            int j = lead + 1;
            if (static_cast<std::size_t>(j) < row.size() &&
                std::isdigit(static_cast<unsigned char>(row[static_cast<std::size_t>(j)])))
                return false;
            if (static_cast<std::size_t>(j) >= row.size())
                return false;
            const char mark = row[static_cast<std::size_t>(j)];
            if (mark != '.' && mark != ')')
                return false;
            ++j;
            if (static_cast<std::size_t>(j) >= row.size() || row[static_cast<std::size_t>(j)] != ' ')
                return false;
            while (static_cast<std::size_t>(j) < row.size() && row[static_cast<std::size_t>(j)] == ' ')
                ++j;
            const std::string label = trim(row.substr(static_cast<std::size_t>(j)));
            if (label.empty() || label.size() > 200)
                return false;
            item->number = digit - '0';
            item->lead = lead;
            item->label = label;
            return true;
        }

        // "Checks    Confirm", or a row that is only "Confirm". A sentence
        // that merely contains the word is not a tab.
        bool tab_row(const std::string &row)
        {
            const std::string t = trim(row);
            if (t.empty() || t.find('?') != std::string::npos || t.size() > 160)
                return false;
            if (t == "Confirm")
                return true;
            const auto gap = t.rfind("  ");
            if (gap == std::string::npos)
                return false;
            return trim(t.substr(gap)) == "Confirm";
        }

        // The tab labels ("Checks", "Confirm"), or none: the dialog's tabs.
        std::vector<std::string> tab_labels(const std::vector<std::string> &norm, int hint)
        {
            for (int r = 0; r < hint; ++r)
            {
                if (!tab_row(norm[static_cast<std::size_t>(r)]))
                    continue;
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (t == "Confirm")
                    return {t};
                std::vector<std::string> toks;
                std::string cur;
                int spaces = 0;
                for (const char c : t)
                {
                    if (c == ' ')
                    {
                        ++spaces;
                        continue;
                    }
                    if (spaces >= 2 && !cur.empty())
                    {
                        toks.push_back(std::move(cur));
                        cur.clear();
                    }
                    else if (spaces == 1 && !cur.empty())
                        cur.push_back(' ');
                    spaces = 0;
                    cur.push_back(c);
                }
                if (!cur.empty())
                    toks.push_back(std::move(cur));
                if (toks.size() >= 2 && toks.back() == "Confirm")
                    return toks;
            }
            return {};
        }

        std::string form_of(const std::vector<std::string> &tabs)
        {
            std::string form;
            for (const auto &t : tabs)
                form += (form.empty() ? "" : "\x1e") + t;
            return tabs.size() >= 2 ? form : std::string{};
        }

        bool take_box(std::string *label, bool *on)
        {
            const std::string off = "[ ] ";
            const std::string on_a = "[\xE2\x9C\x93] "; // ✓
            const std::string on_b = "[\xE2\x9C\x94] "; // ✔
            const std::string *mark = nullptr;
            if (label->starts_with(off))
            {
                mark = &off;
                *on = false;
            }
            else if (label->starts_with(on_a))
            {
                mark = &on_a;
                *on = true;
            }
            else if (label->starts_with(on_b))
            {
                mark = &on_b;
                *on = true;
            }
            if (!mark)
                return false;
            *label = trim(label->substr(mark->size()));
            return !label->empty();
        }

        bool is_text_option(const std::string &label)
        {
            return label == "Type your own answer" || label.rfind("Type your own answer ", 0) == 0;
        }

        // packages/tui routes/session: a 42-column sidebar beside the session
        // on a terminal wider than 120 columns, on the same rows.
        constexpr int kSidebarWidth = 42;
        constexpr int kWideCols = 120;

        // The rows left of the sidebar through phone_row(), and where each
        // one's text must stop (text_edge).
        std::vector<std::string> normalized(const ScreenScan &scan, std::vector<int> *edges)
        {
            const int cols = screen_columns(scan);
            const int edge = cols > kWideCols ? cols - kSidebarWidth : cols;
            std::vector<std::string> norm;
            norm.reserve(scan.rows.size());
            for (const auto &r : scan.rows)
            {
                const std::string cut = cut_at_column(r, edge);
                norm.push_back(phone_row(cut));
                edges->push_back(text_edge(cut, edge));
            }
            return norm;
        }

        std::optional<DetectedPrompt> review_card(const std::vector<std::string> &norm, int hint,
                                                  const std::string &action)
        {
            if (action != "submit")
                return std::nullopt;
            int review = -1;
            for (int r = 0; r < hint; ++r)
            {
                if (trim(norm[static_cast<std::size_t>(r)]) == "Review")
                    review = r;
            }
            if (review < 0)
                return std::nullopt;
            DetectedPrompt p;
            p.kind = "buttons";
            p.question = "Submit these answers?";
            p.labels = {"Submit", "Dismiss"};
            p.keys = {"\r", "\x1b"};
            p.cursor = 0;
            for (int r = review + 1; r < hint; ++r)
            {
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (!t.empty() && !is_rule_row(t))
                    p.detail.push_back(t);
            }
            set_prompt_signature(p);
            return p;
        }

        std::optional<DetectedPrompt> question_card(const std::vector<std::string> &norm,
                                                    const std::vector<int> &edges, int cursor_row)
        {
            int hint = -1;
            std::string action;
            for (int r = static_cast<int>(norm.size()) - 1; r >= 0; --r)
            {
                if (hint_row(norm[static_cast<std::size_t>(r)], &action))
                {
                    hint = r;
                    break;
                }
            }
            if (hint < 0)
                return std::nullopt;

            std::optional<std::vector<Opt>> best;
            for (int i = 0; i < hint; ++i)
            {
                Opt first;
                if (!parse_item(norm[static_cast<std::size_t>(i)], &first) || first.number != 1)
                    continue;
                first.row = i;
                std::vector<Opt> items{first};
                int end = i;
                int desc = 0;
                for (int j = i + 1; j < hint; ++j)
                {
                    Opt next;
                    if (parse_item(norm[static_cast<std::size_t>(j)], &next) &&
                        next.number == static_cast<int>(items.size()) + 1)
                    {
                        next.row = j;
                        items.push_back(std::move(next));
                        end = j;
                        desc = 0;
                        continue;
                    }
                    const std::string t = trim(norm[static_cast<std::size_t>(j)]);
                    if (t.empty())
                    {
                        Opt ahead;
                        if (j + 1 < hint && parse_item(norm[static_cast<std::size_t>(j + 1)], &ahead) &&
                            ahead.number == static_cast<int>(items.size()) + 1)
                            continue;
                        break;
                    }
                    if (tab_row(norm[static_cast<std::size_t>(j)]) || hint_row(norm[static_cast<std::size_t>(j)], nullptr))
                        break;
                    if (desc < kOptionRows && leading_spaces(norm[static_cast<std::size_t>(j)]) > items.back().lead &&
                        !parse_item(norm[static_cast<std::size_t>(j)], &next))
                    {
                        // The label wrapped where its row reached the edge;
                        // otherwise this is its description.
                        Opt &opt = items.back();
                        const auto above = static_cast<std::size_t>(j - 1);
                        if (opt.description.empty() && wraps_onto(norm[above], t, edges[above]))
                            opt.label += " " + t;
                        else
                            opt.description += (opt.description.empty() ? "" : " ") + t;
                        end = j;
                        ++desc;
                        continue;
                    }
                    break;
                }
                if (items.size() < 2)
                    continue;
                bool noisy = false;
                for (int r = end + 1; r < hint; ++r)
                {
                    const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                    if (t.empty() || is_rule_row(t) || tab_row(norm[static_cast<std::size_t>(r)]))
                        continue;
                    noisy = true;
                    break;
                }
                if (!noisy)
                    best = std::move(items);
            }
            if (!best)
            {
                auto review = review_card(norm, hint, action);
                if (review)
                    review->form = form_of(tab_labels(norm, hint));
                return review;
            }

            const int first_row = best->front().row;
            int nearest = -1;
            int qmark = -1;
            int seen = 0;
            int blanks = 0;
            for (int r = first_row - 1; r >= 0 && seen < 4; --r)
            {
                if (tab_row(norm[static_cast<std::size_t>(r)]))
                    continue;
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (t.empty() || is_rule_row(t))
                {
                    if (++blanks >= 2)
                        break;
                    continue;
                }
                blanks = 0;
                ++seen;
                if (nearest < 0)
                    nearest = r;
                if (qmark < 0 && t.find('?') != std::string::npos)
                    qmark = r;
            }
            const int q = qmark >= 0 ? qmark : nearest;
            if (q < 0)
                return std::nullopt;

            struct Built
            {
                std::string label;
                std::string description;
                int row = 0;
                bool box = false;
                bool on = false;
                bool text = false;
            };
            std::vector<Built> built;
            bool any_box = false;
            for (const auto &opt : *best)
            {
                Built b;
                b.label = opt.label;
                b.description = opt.description;
                b.row = opt.row;
                b.box = take_box(&b.label, &b.on);
                b.text = is_text_option(b.label);
                any_box = any_box || b.box;
                built.push_back(std::move(b));
            }
            // "Type your own answer" is last. On a multi-select it enters an
            // editor instead of toggling, so the card lists the checkboxes.
            int custom_row = -1;
            if (any_box && !built.empty() && built.back().text)
            {
                custom_row = built.back().row;
                built.pop_back();
            }
            if (built.size() < 2 && !any_box)
                return std::nullopt;
            const auto tabs = tab_labels(norm, hint);
            if (any_box && tabs.empty())
                return std::nullopt; // a multi-select always has a Confirm tab

            DetectedPrompt p;
            p.kind = "menu";
            p.question = trim(norm[static_cast<std::size_t>(q)]);
            p.multi = any_box;
            for (int r = q - 1, kept = 0; r >= 0 && kept < 4; --r)
            {
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (t.empty() || is_rule_row(t))
                    break;
                if (tab_row(norm[static_cast<std::size_t>(r)]))
                    continue;
                p.detail.insert(p.detail.begin(), t);
                ++kept;
            }
            for (int r = q + 1; r < first_row; ++r)
            {
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (!t.empty() && !is_rule_row(t) && !tab_row(norm[static_cast<std::size_t>(r)]))
                    p.detail.push_back(t);
            }
            for (std::size_t i = 0; i < built.size(); ++i)
            {
                if (built[i].text && p.text_option < 0)
                    p.text_option = static_cast<int>(p.labels.size());
                p.labels.push_back(built[i].label);
                p.descriptions.push_back(built[i].description);
                if (p.multi)
                    p.checked.push_back(built[i].on);
            }
            // The terminal cursor sits on the highlighted option (or the
            // description under it). That is how a "Type your own answer"
            // row, once chosen, takes the phone's next message — the same
            // rule as Claude's text option. Digits do not need it.
            if (cursor_row >= 0 && (custom_row < 0 || cursor_row < custom_row))
            {
                for (std::size_t i = 0; i < built.size(); ++i)
                {
                    const int from = built[i].row;
                    const int to = i + 1 < built.size() ? built[i + 1].row
                                                        : (custom_row >= 0 ? custom_row : hint);
                    if (cursor_row >= from && cursor_row < to)
                        p.cursor = static_cast<int>(i);
                }
            }
            p.form = form_of(tabs);
            if (p.multi)
            {
                p.digit_toggle = true;
                // Right to the next tab: Confirm right after this question
                // ("Checks  Confirm") takes Enter; another question is next.
                if (tabs.size() <= 2)
                    p.submit_keys = {"\x1b[C", "\r"};
                else
                    p.submit_keys = {"\x1b[C"};
            }
            set_prompt_signature(p);
            return p;
        }

        class OpenCodeParser : public PromptParser
        {
        public:
            const char *name() const override { return "opencode"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                std::vector<int> edges;
                const auto norm = normalized(scan, &edges);
                if (auto q = question_card(norm, edges, scan.cursor_row))
                    return q;
                if (rules.buttons.enabled)
                    return parse_buttons(scan, rules);
                return std::nullopt;
            }
        };
    } // namespace

    void register_opencode_parser() { register_prompt_parser(std::make_unique<OpenCodeParser>()); }

} // namespace yrun
