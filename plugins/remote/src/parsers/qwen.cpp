// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Qwen Code's AskUserQuestion form, then its permission menus.
//
// The permission prompts ("Allow once" …) are the shared menu reader, which
// needs a question ending in "?". The question tool draws a form instead
// (qwen-code 0.26.4, AskUserQuestionDialog):
//
//   ▸ Color   Size ✓   Pet   Submit       tabs, with several questions
//
//   Color                                  the question (a lone question has
//                                          its header above it instead)
//   ❯ 1. Red                               ❯ marks the selection
//        Red                               a dim description under each
//     2. Green
//     3. Type something...                 a field for typed text, last
//
//   ↑/↓: Navigate | ←/→: Switch tabs | Enter: Select | Esc: Cancel
//
// Keys: a number picks a single-choice option and moves to the next tab (a
// lone question is answered). The last number, Type something, only moves to
// its field: the phone's next message is typed there and Enter sends it. In
// a multi-select ("[ ]" / "[✓]", footer "Space: Toggle") the number only
// moves the selection, Space toggles and Enter confirms. The Submit tab
// ("Ready to submit your answers?") is "1. Submit answers / 2. Cancel", where
// the number only moves the selection and Enter picks. The tab headers are the
// form's identity: moving between its questions does not withdraw cards.
// Keys go one per write: a chunk of several characters may reach Qwen as a
// paste.
//
// A transcript taller than the window has a scrollbar in the screen's last
// column, drawn when it scrolls and hidden after 1.5 s. It is cut off first:
// a question reads the same with and without it.
//
// Qwen Code 0.30 keeps its status ("⠏ Waiting for user confirmation...") on
// the window's last row, however far below the prompt that is.

#include "parser.h"
#include "common.h"
#include "screen.h"

#include <cctype>

namespace yrun
{
    namespace
    {
        const std::string kSelected = "\xE2\x9D\xAF "; // "❯ "
        const std::string kTabMark = "\xE2\x96\xB8 ";  // "▸ "
        const std::string kAnswered = " \xE2\x9C\x93"; // " ✓"
        const std::string kBoxOff = "[ ] ";
        const std::string kBoxOn = "[\xE2\x9C\x93] ";                      // "[✓] "
        const std::string kFooter = "\xE2\x86\x91/\xE2\x86\x93: Navigate"; // "↑/↓: Navigate"
        const std::string kReady = "Ready to submit your answers?";

        struct Item
        {
            int row = 0;
            int number = 0;
            int lead = 0; // display column of the number
            bool selected = false;
            bool box = false;
            bool on = false;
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

        std::string drop_answered(std::string s)
        {
            if (s.size() > kAnswered.size() && s.ends_with(kAnswered))
                s.resize(s.size() - kAnswered.size());
            return trim(s);
        }

        // "❯ 1. Red", "  2. Green", "  [✓] 1. Small", "❯ 4." (its field,
        // empty and selected). The label may be empty only for that field.
        bool parse_item(const std::string &row, Item *item)
        {
            std::size_t at = static_cast<std::size_t>(leading_spaces(row));
            item->selected = row.compare(at, kSelected.size(), kSelected) == 0;
            if (item->selected)
                at += kSelected.size();
            while (at < row.size() && row[at] == ' ')
                ++at;
            item->box = false;
            item->on = false;
            if (row.compare(at, kBoxOff.size(), kBoxOff) == 0)
            {
                item->box = true;
                at += kBoxOff.size();
            }
            else if (row.compare(at, kBoxOn.size(), kBoxOn) == 0)
            {
                item->box = item->on = true;
                at += kBoxOn.size();
            }
            const std::size_t digits = at;
            while (at < row.size() && std::isdigit(static_cast<unsigned char>(row[at])) && at - digits < 2)
                ++at;
            if (at == digits || at >= row.size() || row[at] != '.' || row[digits] == '0')
                return false;
            item->number = std::stoi(row.substr(digits, at - digits));
            // Columns, not bytes: "❯" and "✓" are three bytes, one column.
            item->lead = display_width(row.substr(0, digits));
            ++at;
            if (at < row.size() && row[at] != ' ')
                return false;
            item->label = drop_answered(at < row.size() ? row.substr(at) : std::string{});
            return item->label.size() <= 200;
        }

        // The rows without the scrollbar: in the last column, rows in one run
        // that are its track "│" or its thumb "█", with a blank beside them.
        std::vector<std::string> without_scrollbar(const std::vector<std::string> &rows, int cols)
        {
            auto out = rows;
            const auto cells = cell_rows(rows);
            const auto last = static_cast<std::size_t>(cols - 1);
            auto bar = [&](std::size_t r)
            {
                const auto &c = cells[r];
                return cols >= 2 && c.size() == last + 1 && (c[last] == U'\u2588' || c[last] == U'\u2502') &&
                       c[last - 1] == U' ';
            };
            for (std::size_t r = 0; r < rows.size();)
            {
                const std::size_t top = r;
                bool thumb = false;
                for (; r < rows.size() && bar(r); ++r)
                    thumb = thumb || cells[r][last] == U'\u2588';
                if (thumb && r - top >= 3)
                {
                    for (std::size_t k = top; k < r; ++k)
                    {
                        out[k] = cut_at_column(rows[k], cols - 1);
                        out[k].erase(out[k].find_last_not_of(' ') + 1);
                    }
                }
                if (r == top)
                    ++r;
            }
            return out;
        }

        bool footer_row(const std::string &row) { return trim(row).starts_with(kFooter); }

        // "▸ Color   Size ✓   Pet   Submit": the headers, marks dropped.
        std::vector<std::string> tab_labels(const std::string &row, int *active = nullptr)
        {
            const std::string t = trim(row);
            if (t.find(kTabMark) == std::string::npos || !(t.ends_with("Submit") || t.ends_with("Submit" + kAnswered)))
                return {};
            std::vector<std::string> tabs;
            std::string cur;
            int spaces = 0;
            int selected = -1;
            for (std::size_t i = 0; i < t.size(); ++i)
            {
                if (t.compare(i, kTabMark.size(), kTabMark) == 0)
                {
                    if (selected >= 0)
                        return {};
                    // The header before the mark may still be in cur.
                    selected = static_cast<int>(tabs.size()) + (cur.empty() ? 0 : 1);
                    i += kTabMark.size() - 1;
                    spaces = 2; // a mark starts a header
                    continue;
                }
                if (t[i] == ' ')
                {
                    ++spaces;
                    continue;
                }
                if (spaces >= 2 && !cur.empty())
                {
                    tabs.push_back(drop_answered(cur));
                    cur.clear();
                }
                else if (spaces == 1 && !cur.empty())
                    cur.push_back(' ');
                spaces = 0;
                cur.push_back(t[i]);
            }
            if (!cur.empty())
                tabs.push_back(drop_answered(cur));
            if (tabs.size() < 3 || selected < 0 || selected >= static_cast<int>(tabs.size()))
                return {}; // two questions, then Submit
            if (active)
                *active = selected;
            return tabs;
        }

        std::string form_of(const std::vector<std::string> &tabs)
        {
            std::string form;
            for (const auto &t : tabs)
                form += (form.empty() ? "" : "\x1e") + t;
            return form;
        }

        // `raw`: the rows as drawn, `norm` through phone_row().
        std::optional<DetectedPrompt> question_form(const std::vector<std::string> &raw,
                                                    const std::vector<std::string> &norm, int cols)
        {
            int footer = -1;
            for (int r = static_cast<int>(norm.size()) - 1; r >= 0 && footer < 0; --r)
            {
                if (footer_row(norm[static_cast<std::size_t>(r)]))
                    footer = r;
            }
            if (footer < 0)
                return std::nullopt;
            // The footer may wrap on a narrow terminal.
            std::string hint = trim(norm[static_cast<std::size_t>(footer)]);
            if (static_cast<std::size_t>(footer + 1) < norm.size())
                hint += " " + trim(norm[static_cast<std::size_t>(footer + 1)]);
            const bool multi_footer = hint.find("Space: Toggle") != std::string::npos;

            // The numbered rows nearest the footer: 1, 2, … with descriptions
            // (indented past the number) between them, then blank rows only.
            // A label too long for its row wraps there too: a row under one
            // that reached the edge continues the label.
            std::optional<std::vector<Item>> best;
            for (int i = 0; i < footer; ++i)
            {
                Item first;
                if (!parse_item(norm[static_cast<std::size_t>(i)], &first) || first.number != 1)
                    continue;
                first.row = i;
                std::vector<Item> items{first};
                std::vector<std::vector<std::string>> desc(1);
                int end = i;
                for (int j = i + 1; j < footer; ++j)
                {
                    const std::string &row = norm[static_cast<std::size_t>(j)];
                    Item next;
                    if (parse_item(row, &next) && next.number == static_cast<int>(items.size()) + 1)
                    {
                        next.row = j;
                        items.push_back(std::move(next));
                        desc.emplace_back();
                        end = j;
                        continue;
                    }
                    if (trim(row).empty())
                        break;
                    if (leading_spaces(row) > items.back().lead && static_cast<int>(desc.back().size()) < kOptionRows)
                    {
                        const auto above = static_cast<std::size_t>(j - 1);
                        if (desc.back().empty() && wraps_onto(norm[above], row, text_edge(raw[above], cols)))
                            items.back().label += " " + trim(row);
                        else
                            desc.back().push_back(trim(row));
                        end = j;
                        continue;
                    }
                    break;
                }
                bool clean = items.size() >= 2;
                for (int r = end + 1; clean && r < footer; ++r)
                    clean = trim(norm[static_cast<std::size_t>(r)]).empty();
                if (!clean)
                    continue;
                for (std::size_t k = 0; k < items.size(); ++k)
                {
                    std::string d;
                    for (const auto &part : desc[k])
                        d += (d.empty() ? "" : " ") + part;
                    if (d != items[k].label)
                        items[k].description = d;
                }
                best = std::move(items);
            }
            if (!best)
                return std::nullopt;
            auto &items = *best;

            // The question: the block of rows above the options; above it, a
            // lone question's header or the form's tabs.
            auto block_above = [&](int below)
            {
                int r = below - 1;
                while (r >= 0 && trim(norm[static_cast<std::size_t>(r)]).empty() && below - r <= 2)
                    --r;
                std::vector<std::string> rows;
                for (; r >= 0 && rows.size() < 4; --r)
                {
                    const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                    if (t.empty() || is_rule_row(t) || !tab_labels(t).empty())
                        break;
                    rows.insert(rows.begin(), t);
                }
                return std::make_pair(rows, r + 1);
            };
            const auto [question_rows, question_top] = block_above(items.front().row);
            if (question_rows.empty())
                return std::nullopt;
            std::string question;
            for (const auto &q : question_rows)
                question += (question.empty() ? "" : " ") + q;

            // The form's tabs sit above the question (on the Submit tab, above
            // the answers); a lone question has its header there instead.
            DetectedPrompt p;
            std::vector<std::string> tabs;
            std::string header;
            for (int r = question_top - 1; r >= 0 && r >= question_top - 12; --r)
            {
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (auto found = tab_labels(t, &p.active_tab); !found.empty())
                {
                    tabs = std::move(found);
                    header = tabs[static_cast<std::size_t>(p.active_tab)];
                    break;
                }
            }
            if (tabs.empty())
            {
                for (int r = question_top - 1; r >= 0 && r >= question_top - 2 && header.empty(); --r)
                    header = trim(norm[static_cast<std::size_t>(r)]);
            }

            p.kind = "menu";
            p.question = question;
            if (!header.empty() && header != question && header != "Submit")
                p.detail.push_back(header);
            p.form = tabs.empty() ? std::string{} : form_of(tabs);

            // The Submit tab: what was answered, then Submit / Cancel.
            if (question == kReady)
            {
                if (items.size() != 2)
                    return std::nullopt;
                for (int r = question_top - 1; r >= 0; --r)
                {
                    const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                    if (t == "Your answers:" || !tab_labels(t).empty())
                        break;
                    if (!t.empty())
                        p.detail.insert(p.detail.begin(), t);
                }
                for (std::size_t k = 0; k < items.size(); ++k)
                {
                    p.labels.push_back(items[k].label);
                    p.descriptions.push_back(items[k].description);
                    p.keys.push_back(std::to_string(k + 1));
                    if (items[k].selected)
                        p.cursor = static_cast<int>(k);
                }
                p.number_moves = true;
                set_prompt_signature(p);
                return p;
            }

            // The last row is the field for typed text.
            const bool multi = multi_footer || items.front().box;
            for (std::size_t k = 0; k < items.size(); ++k)
            {
                if (items[k].selected)
                    p.cursor = static_cast<int>(k);
            }
            p.text_option = static_cast<int>(items.size()) - 1;
            // Selected, the field shows a "> " prompt before its text.
            if (std::string &field = items.back().label; field == ">" || field.starts_with("> "))
                field = trim(field.substr(1));
            if (items.back().label.empty())
                items.back().label = "Type something...";
            if (multi)
            {
                // The field's checkbox needs typed text: the card lists the others.
                p.multi = true;
                for (std::size_t k = 0; k + 1 < items.size(); ++k)
                {
                    p.labels.push_back(items[k].label);
                    p.descriptions.push_back(items[k].description);
                    p.checked.push_back(items[k].on);
                }
                p.digit_toggle = true;
                p.toggle_keys = " ";
                p.submit_keys = {"\r"};
            }
            else
            {
                for (std::size_t k = 0; k < items.size(); ++k)
                {
                    p.labels.push_back(items[k].label);
                    p.descriptions.push_back(items[k].description);
                    p.keys.push_back(std::to_string(k + 1));
                }
            }
            set_prompt_signature(p);
            return p;
        }

        class QwenParser : public PromptParser
        {
        public:
            const char *name() const override { return "qwen"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                const int cols = screen_columns(scan);
                auto rows = without_scrollbar(scan.rows, cols);
                std::vector<std::string> norm;
                norm.reserve(rows.size());
                for (const auto &r : rows)
                    norm.push_back(phone_row(r));
                if (auto q = question_form(rows, norm, cols))
                    return q;
                // The menu reader takes a menu with many rows under it for
                // history: the status row, a spinner's, is not one of them.
                for (auto row = rows.rbegin(); row != rows.rend(); ++row)
                {
                    if (trim(*row).empty())
                        continue;
                    if (signature_row(*row).empty())
                        row->clear();
                    break;
                }
                return parse_menu({rows, scan.cursor_row, scan.backgrounds, scan.open}, rules);
            }
        };
    } // namespace

    void register_qwen_parser() { register_prompt_parser(std::make_unique<QwenParser>()); }

} // namespace yrun
