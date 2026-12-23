// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Prompt detection — see detect.h.
#include "detect.h"
#include "common.h"
#include "parser.h"
#include "screen.h"

#include <algorithm>
#include <regex>

namespace yrun
{
    namespace
    {
        std::string regex_escape(const std::string &s)
        {
            static const std::string kSpecial = R"(\^$.|?*+()[]{})";
            std::string out;
            for (const char c : s)
            {
                if (kSpecial.find(c) != std::string::npos)
                    out.push_back('\\');
                out.push_back(c);
            }
            return out;
        }

        int leading_spaces(const std::string &s)
        {
            int n = 0;
            while (static_cast<std::size_t>(n) < s.size() && s[static_cast<std::size_t>(n)] == ' ')
                ++n;
            return n;
        }

        // Columns of the first `bytes` bytes of a row (code points; the
        // characters menus use are all one column wide).
        int columns(const std::string &s, std::size_t bytes)
        {
            int n = 0;
            for (std::size_t i = 0; i < bytes && i < s.size(); ++i)
            {
                if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80)
                    ++n;
            }
            return n;
        }

        bool is_rule_row(const std::string &row)
        {
            // phone_row() turns every rule and box edge into a run of "─".
            if (row.empty() || row.size() % 3 != 0)
                return false;
            for (std::size_t i = 0; i < row.size(); i += 3)
            {
                if (row.compare(i, 3, "\xE2\x94\x80") != 0)
                    return false;
            }
            return true;
        }

        void finish(DetectedPrompt &p) { set_prompt_signature(p); }

        // Up to `max` non-empty rows above `row`, top to bottom, stopping at a
        // rule (the edge of the dialog) or, with `stop_at_blank`, a blank row.
        std::vector<std::string> context_above(const std::vector<std::string> &norm, int row,
                                               int max, bool stop_at_blank)
        {
            std::vector<std::string> out;
            for (int r = row - 1; r >= 0 && static_cast<int>(out.size()) < max; --r)
            {
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (t.empty())
                {
                    if (stop_at_blank)
                        break;
                    continue;
                }
                if (is_rule_row(t))
                    break;
                out.insert(out.begin(), t);
            }
            return out;
        }

        // "Add file? (Y)es/(N)o/(D)on't ask again [Yes]:" → (Yes, y), (No, n),
        // (Don't ask again, d): the options are the "/"-separated words from
        // the first "(X)" up to a "[default]". Empty unless every one of them
        // carries its letter.
        std::vector<std::pair<std::string, std::string>> letter_options(const std::string &row)
        {
            static const std::regex letter(R"(\(([A-Za-z])\))");
            std::smatch m;
            if (!std::regex_search(row, m, letter))
                return {};
            const auto start = static_cast<std::size_t>(m.position(0));
            const auto bracket = row.find('[', start);
            std::string list = row.substr(start, bracket == std::string::npos ? std::string::npos : bracket - start);
            std::vector<std::pair<std::string, std::string>> out;
            for (std::string piece : split(list, '/'))
            {
                piece = trim(piece);
                std::smatch pm;
                if (!std::regex_search(piece, pm, letter))
                    return {};
                const std::string key = lower(pm[1].str());
                std::string label = pm.prefix().str() + pm[1].str() + pm.suffix().str();
                out.emplace_back(trim(label), key);
            }
            return out;
        }

        std::optional<DetectedPrompt> detect_yes_no(const std::vector<std::string> &norm, int cursor_row,
                                                    const YesNoRule &rule)
        {
            // Only the row the program waits on: "[y/N]" further up is history.
            if (cursor_row < 0 || cursor_row >= static_cast<int>(norm.size()))
                return std::nullopt;
            const std::string row = trim(norm[static_cast<std::size_t>(cursor_row)]);
            if (row.empty())
                return std::nullopt;
            bool hit = false;
            for (const auto &pat : rule.patterns)
            {
                try
                {
                    if (std::regex_search(row, std::regex(pat)))
                    {
                        hit = true;
                        break;
                    }
                }
                catch (const std::regex_error &)
                {
                }
            }
            if (!hit)
                return std::nullopt;
            DetectedPrompt p;
            p.kind = "yes_no";
            p.question = row;
            p.detail = context_above(norm, cursor_row, 4, /*stop_at_blank*/ true);
            p.labels = {"Yes", "No"};
            // "(yes/no/[fingerprint])?": ssh takes the word, not its letter.
            static const std::regex words(R"(\byes\]?\s?[/|,]\s?\[?no\b)", std::regex::icase);
            if (rule.yes == "y" && rule.no == "n" && std::regex_search(row, words))
                p.keys = {"yes", "no"};
            if (rule.letters)
            {
                if (auto opts = letter_options(row); opts.size() >= 2)
                {
                    p.labels.clear();
                    p.keys.clear();
                    for (auto &[label, key] : opts)
                    {
                        p.labels.push_back(std::move(label));
                        p.keys.push_back(std::move(key));
                    }
                }
            }
            finish(p);
            return p;
        }

        bool row_matches(const std::string &row, const RowRule &rule)
        {
            for (const auto &pat : rule.patterns)
            {
                try
                {
                    if (std::regex_search(row, std::regex(pat, std::regex::ECMAScript | std::regex::icase)))
                        return true;
                }
                catch (const std::regex_error &)
                {
                }
            }
            return false;
        }

        // The question ending on row `at` (a row the terminal wrapped is part
        // of the one above it); `at` is then its first row.
        std::string question_row(const std::vector<std::string> &rows, const std::vector<bool> &wrapped, int &at)
        {
            std::string q = rows[static_cast<std::size_t>(at)];
            while (at > 0 && static_cast<std::size_t>(at) <= wrapped.size() && wrapped[static_cast<std::size_t>(at) - 1])
                q = rows[static_cast<std::size_t>(--at)] + q;
            return trim(phone_row(q));
        }

        DetectedPrompt field_prompt(const char *kind, const std::vector<std::string> &rows, int at, std::string question)
        {
            std::vector<std::string> norm;
            for (const auto &r : rows)
                norm.push_back(phone_row(r));
            DetectedPrompt p;
            p.kind = kind;
            p.question = std::move(question);
            p.detail = context_above(norm, at, 3, /*stop_at_blank*/ true);
            finish(p);
            return p;
        }

        // Hidden input. `named`: only a question one of the patterns matches.
        std::optional<DetectedPrompt> detect_secret(const std::vector<std::string> &rows, int cursor_row,
                                                    const RowRule &rule, HiddenInput hidden,
                                                    const std::vector<bool> &wrapped, bool named)
        {
            if (!rule.enabled || hidden == HiddenInput::No || cursor_row < 0 ||
                cursor_row >= static_cast<int>(rows.size()))
                return std::nullopt;
            int at = cursor_row;
            std::string row = question_row(rows, wrapped, at);
            // What was typed so far, where the program shows a mark per key.
            for (const std::string_view mark : {"*", "\xE2\x80\xA2", "\xE2\x97\x8F"}) // * • ●
            {
                while (row.ends_with(mark))
                    row.resize(row.size() - mark.size());
            }
            row = trim(row);
            const bool on_row = !row.empty();
            if (!on_row && hidden == HiddenInput::Line)
            {
                // The question on a line of its own: echo "Password:"; read -s x
                for (int r = cursor_row - 1; r >= 0 && r >= cursor_row - 2 && row.empty(); --r)
                {
                    at = r;
                    row = question_row(rows, wrapped, at);
                }
            }
            if (row.empty())
                return std::nullopt;
            if (!row_matches(row, rule))
            {
                // Echo is also off while a program merely works. What it
                // left on the line it reads from is its question; a finished
                // line above is only when it reads like one.
                if (named || hidden != HiddenInput::Line || (!on_row && row.back() != ':' && row.back() != '?'))
                    return std::nullopt;
            }
            return field_prompt("secret", rows, at, std::move(row));
        }

        struct Item
        {
            int row = 0;
            int number = 0;
            std::string label;
            std::string description; // the rows under the label that do not continue it
            bool selected = false;
            int lead = 0;       // columns before the marker/number
            int label_col = 0;  // column the label starts at (continuations align to it)
            int box = -1;       // checkbox: 0 unchecked, 1 checked, -1 none
            int panel_col = -1; // a box drawn beside the option starts here
        };

        // A box drawn beside an option, on its row (Claude's previews: the
        // selected option's code to the right of the options): where it
        // starts in `label`, after a gap of spaces, or npos.
        std::size_t side_panel_at(const std::string &label)
        {
            for (std::size_t i = 2; i + 1 < label.size(); ++i)
            {
                const auto lead = static_cast<unsigned char>(label[i]);
                const auto next = static_cast<unsigned char>(label[i + 1]);
                // U+2500–U+257F box drawing: E2 94 xx, E2 95 xx.
                if (lead == 0xE2 && (next == 0x94 || next == 0x95) && label[i - 1] == ' ' && label[i - 2] == ' ')
                    return i;
            }
            return std::string::npos;
        }

        // `raw` are the rows as drawn; `norm` the same rows through phone_row().
        std::optional<DetectedPrompt> detect_menu(const std::vector<std::string> &raw,
                                                  const std::vector<std::string> &norm,
                                                  int screen_cols, const MenuRule &rule)
        {
            std::string marks;
            for (const auto &m : rule.cursor)
                marks += (marks.empty() ? "" : "|") + regex_escape(m);
            // A menu without numbers: every row starts with a mark, the
            // selected row's or one of the others' (`unselected`).
            const bool numbered = rule.unselected.empty();
            std::string other;
            for (const auto &m : rule.unselected)
                other += (other.empty() ? "" : "|") + regex_escape(m);
            std::regex item_re, question_re;
            std::optional<std::regex> input_re, text_re;
            try
            {
                item_re = numbered ? std::regex("^( *)(?:(" + marks + ") *)?([0-9]{1,2})[.)] +(\\S.*)$")
                                   : std::regex("^( *)(?:(" + marks + ")|(" + other + ")) +(\\S.*)$");
                question_re = std::regex(rule.question);
                if (!rule.input_row.empty())
                    input_re.emplace(rule.input_row);
                if (!rule.text_option.empty())
                    text_re.emplace(rule.text_option);
            }
            catch (const std::regex_error &)
            {
                return std::nullopt;
            }

            const int n = static_cast<int>(norm.size());
            std::vector<std::optional<Item>> parsed(norm.size());
            int last_text = -1;
            for (int i = 0; i < n; ++i)
            {
                const std::string &row = norm[static_cast<std::size_t>(i)];
                if (!trim(row).empty())
                    last_text = i;
                std::smatch m;
                if (!std::regex_match(row, m, item_re))
                    continue;
                Item it;
                it.row = i;
                it.number = numbered ? std::stoi(m[3].str()) : 0;
                it.label = trim(m[4].str());
                it.selected = m[2].matched;
                it.lead = static_cast<int>(m[1].length());
                it.label_col = columns(row, static_cast<std::size_t>(m.position(4)));
                if (const std::size_t at = side_panel_at(it.label); at != std::string::npos)
                {
                    it.panel_col = columns(row, static_cast<std::size_t>(m.position(4)) + at);
                    it.label = trim(it.label.substr(0, at));
                }
                // A checkbox ("[ ] Fake-card fix"): the label is what follows
                // it, and so are its wrapped rows.
                for (const std::string *mark : {&rule.checkbox_off, &rule.checkbox_on})
                {
                    if (!numbered || mark->empty() || !it.label.starts_with(*mark + " "))
                        continue;
                    it.box = mark == &rule.checkbox_on ? 1 : 0;
                    it.label = trim(it.label.substr(mark->size()));
                    it.label_col = columns(
                        row, row.find_first_not_of(' ', static_cast<std::size_t>(m.position(4)) + mark->size()));
                    break;
                }
                parsed[static_cast<std::size_t>(i)] = it;
            }

            // A row of the box beside the options (under them too: its last
            // lines, its own notes): it neither continues an option's label
            // nor counts as text under the menu.
            auto in_panel = [&](int r, int panel_col)
            {
                const std::string &row = raw[static_cast<std::size_t>(r)];
                const std::size_t first = row.find_first_not_of(' ');
                return panel_col >= 0 && first != std::string::npos && columns(row, first) >= panel_col;
            };

            // The unnumbered row that sends a checkbox menu ("Submit"): 1
            // selected, 0 not, -1 not that row.
            auto submit_row = [&](const std::string &row) -> int
            {
                auto is_submit = [&](const std::string &t)
                { return std::find(rule.submit.begin(), rule.submit.end(), t) != rule.submit.end(); };
                if (rule.submit.empty())
                    return -1;
                const std::string t = trim(row);
                for (const auto &mark : rule.cursor)
                {
                    if (t.starts_with(mark))
                        return is_submit(trim(t.substr(mark.size()))) ? 1 : -1;
                }
                return is_submit(t) ? 0 : -1;
            };
            // A rule between two options, with at most one blank row (Claude
            // draws "Chat about this" below one): the row after it, or -1.
            auto after_gap = [&](int j) -> int
            {
                bool crossed = false;
                int k = j;
                for (; k < n && k < j + 2; ++k)
                {
                    const std::string t = trim(norm[static_cast<std::size_t>(k)]);
                    if (is_rule_row(t))
                        crossed = true;
                    else if (!t.empty())
                        break;
                }
                return crossed && k < n ? k : -1;
            };

            // A row at an option's label column, under it: the label wrapped
            // when the row above reached the edge (beside a box, the edge is
            // the box); otherwise the option's description, and so is every
            // row after it.
            auto continue_option = [&](Item &it, int j)
            {
                std::string text = trim(norm[static_cast<std::size_t>(j)]);
                std::string above = norm[static_cast<std::size_t>(j - 1)];
                int edge = text_edge(raw[static_cast<std::size_t>(j - 1)], screen_cols);
                if (it.panel_col >= 0)
                {
                    if (const std::size_t at = side_panel_at(text); at != std::string::npos)
                        text = trim(text.substr(0, at));
                    above = cut_at_column(above, it.panel_col);
                    edge = it.panel_col - 2; // two spaces at least before the box
                }
                if (it.description.empty() && wraps_onto(above, text, edge))
                    it.label += " " + text;
                else
                    it.description += (it.description.empty() ? "" : " ") + text;
            };

            // The bottom-most well-formed menu: 1..N in order, N ≥ 2, exactly
            // one selected row, wrapped labels and descriptions at the label
            // column. (Marked: rows that follow one another, at one indentation.)
            struct Menu
            {
                std::vector<Item> items;
                int end = -1;    // its last row
                int submit = -1; // checkbox menu: how many options are above its submit row
                bool submit_selected = false;
            };
            std::optional<Menu> best;
            for (int i = 0; i < n; ++i)
            {
                const auto &first = parsed[static_cast<std::size_t>(i)];
                if (!first || (numbered ? first->number != 1
                                        : i > 0 && parsed[static_cast<std::size_t>(i - 1)].has_value()))
                    continue;
                Menu menu;
                menu.items = {*first};
                menu.end = i;
                int continuations = 0;
                for (int j = i + 1; j < n; ++j)
                {
                    const auto &it = parsed[static_cast<std::size_t>(j)];
                    const int next = static_cast<int>(menu.items.size()) + 1;
                    if (it && (numbered ? it->number == next
                                        : it->lead == menu.items.front().lead && j == menu.end + 1))
                    {
                        menu.items.push_back(*it);
                        menu.end = j;
                        continuations = 0;
                        continue;
                    }
                    const std::string &row = norm[static_cast<std::size_t>(j)];
                    if (const int s = numbered && menu.submit < 0 ? submit_row(row) : -1; s >= 0)
                    {
                        menu.submit = static_cast<int>(menu.items.size());
                        menu.submit_selected = s == 1;
                        menu.end = j;
                        continuations = kOptionRows; // nothing continues the option above it
                        continue;
                    }
                    if (!it && !trim(row).empty() && continuations < kOptionRows &&
                        leading_spaces(row) == menu.items.back().label_col &&
                        !in_panel(j, menu.items.back().panel_col))
                    {
                        continue_option(menu.items.back(), j);
                        menu.end = j;
                        ++continuations;
                        continue;
                    }
                    if (const int k = numbered ? after_gap(j) : -1;
                        k >= 0 && parsed[static_cast<std::size_t>(k)] &&
                        parsed[static_cast<std::size_t>(k)]->number == next)
                    {
                        j = k - 1;
                        continue;
                    }
                    break;
                }
                int selected = menu.submit_selected ? 1 : 0;
                for (const auto &it : menu.items)
                    selected += it.selected ? 1 : 0;
                if (menu.items.size() >= 2 && selected == 1)
                    best = std::move(menu);
            }
            if (!best)
                return std::nullopt;
            const auto &items = best->items;
            // A menu the program waits on is at the bottom of what it shows,
            // and the program's own input row is not drawn below it. Beside
            // a box, only the text outside the box counts.
            int panel_col = -1;
            for (const auto &it : items)
            {
                if (it.panel_col >= 0 && (panel_col < 0 || it.panel_col < panel_col))
                    panel_col = it.panel_col;
            }
            int under = last_text - best->end;
            if (panel_col >= 0)
            {
                under = 0;
                for (int r = best->end + 1; r <= last_text; ++r)
                {
                    if (!trim(norm[static_cast<std::size_t>(r)]).empty() && !in_panel(r, panel_col))
                        ++under;
                }
            }
            if (under > 6)
                return std::nullopt;
            for (int r = best->end + 1; input_re && r < n; ++r)
            {
                if (std::regex_search(norm[static_cast<std::size_t>(r)], *input_re))
                    return std::nullopt;
            }

            // The question: the nearest row above the menu that reads as one,
            // inside the dialog (no rule crossed, at most context_rows rows up).
            // A menu with the program's free-text option asks whatever its
            // wording ("Pick one."): there the nearest row is the question.
            const int start = items.front().row;
            int q = -1, nearest = -1;
            int seen = 0;
            for (int r = start - 1; r >= 0 && seen <= rule.context_rows; --r)
            {
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (t.empty())
                    continue;
                if (is_rule_row(t))
                    break;
                ++seen;
                if (nearest < 0)
                    nearest = r;
                if (std::regex_search(t, question_re))
                {
                    q = r;
                    break;
                }
            }
            if (q < 0 && text_re && std::any_of(items.begin(), items.end(), [&](const Item &it)
                                                { return std::regex_search(it.label, *text_re); }))
                q = nearest;
            if (q < 0)
                return std::nullopt;

            DetectedPrompt p;
            p.kind = "menu";
            p.panel = panel_col >= 0;
            p.question = trim(norm[static_cast<std::size_t>(q)]);
            // The rest of the dialog, in screen order: what is being asked
            // about (the command, the file, the folder).
            p.detail = context_above(norm, q, rule.context_rows, /*stop_at_blank*/ false);
            for (int r = q + 1; r < start; ++r)
            {
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (!t.empty())
                    p.detail.push_back(t);
            }
            // A multi-question dialog (Claude: "← ☐ Auth ✔ DB ✔ Submit →"):
            // its tab row, without the marks that answering changes, names
            // the form.
            for (const auto &row : p.detail)
            {
                if (!row.starts_with("\xE2\x86\x90") || !row.ends_with("\xE2\x86\x92")) // ← →
                    continue;
                for (const auto &word : split(row, ' '))
                {
                    if (word.empty() || word == "\xE2\x86\x90" || word == "\xE2\x86\x92" ||
                        word == "\xE2\x98\x90" || word == "\xE2\x98\x92" || word == "\xE2\x9C\x94" ||
                        word == "\xE2\x9C\x93") // ☐ ☒ ✔ ✓
                        continue;
                    p.form += (p.form.empty() ? "" : "\x1e") + word;
                }
                break;
            }
            // Rows from the top, as the arrow keys move: a submit row counts
            // between the options above and below it.
            auto position = [&](std::size_t k)
            { return static_cast<int>(k) + (best->submit >= 0 && static_cast<int>(k) >= best->submit ? 1 : 0); };
            p.multi = std::any_of(items.begin(), items.end(), [](const Item &it)
                                  { return it.box >= 0; });
            for (std::size_t k = 0; k < items.size(); ++k)
            {
                const bool text = text_re && std::regex_search(items[k].label, *text_re);
                if (text && p.text_option < 0)
                    p.text_option = position(k);
                if (items[k].selected)
                    p.cursor = position(k);
                // A checkbox menu's options are its checkboxes from the top:
                // not its text option, nor anything after the first other row.
                if (p.multi && (text || items[k].box < 0 || p.labels.size() < k))
                    continue;
                p.labels.push_back(items[k].label);
                p.descriptions.push_back(items[k].description);
                if (p.multi)
                    p.checked.push_back(items[k].box == 1);
            }
            if (best->submit >= 0)
            {
                p.submit = best->submit;
                if (best->submit_selected)
                    p.cursor = best->submit;
            }
            finish(p);
            return p;
        }

        // A row's characters with their screen columns (a wide one takes
        // two) and backgrounds.
        struct Glyph
        {
            char32_t cp;
            int col;
            std::uint32_t bg;
        };
        std::vector<Glyph> glyphs(const std::string &row, const std::vector<std::uint32_t> *bgs)
        {
            std::vector<Glyph> out;
            int col = 0;
            for (const char32_t cp : to_utf32(row))
            {
                const std::size_t k = out.size();
                out.push_back({cp, col, bgs && k < bgs->size() ? (*bgs)[k] : 0});
                col += std::max(cell_width(cp), 1);
            }
            return out;
        }

        bool side_border(char32_t cp)
        {
            return cp == 0x2502 || cp == 0x2503 || cp == 0x2551; // │ ┃ ║
        }

        // Where each label of `set` stands on the row, left to right: on its
        // own (a space or a box edge on each side) with only spaces between
        // one and the next. Glyph ranges [begin, end); empty unless all.
        std::vector<std::pair<std::size_t, std::size_t>> find_buttons(const std::vector<Glyph> &g,
                                                                      const std::vector<std::u32string> &set)
        {
            std::vector<std::pair<std::size_t, std::size_t>> at;
            std::size_t from = 0;
            for (const auto &label : set)
            {
                bool found = false;
                for (std::size_t i = from; i + label.size() <= g.size(); ++i)
                {
                    if (!at.empty() && g[i].cp != U' ' && i > at.back().second)
                    {
                        bool gap = true; // only spaces since the previous button
                        for (std::size_t k = at.back().second; k < i && gap; ++k)
                            gap = g[k].cp == U' ';
                        if (!gap)
                            break;
                    }
                    bool same = true;
                    for (std::size_t k = 0; k < label.size() && same; ++k)
                        same = g[i + k].cp == label[k];
                    const std::size_t end = i + label.size();
                    if (!same || (i > 0 && g[i - 1].cp != U' ' && !side_border(g[i - 1].cp)) ||
                        (end < g.size() && g[end].cp != U' ' && !side_border(g[end].cp)) ||
                        (!at.empty() && i == at.back().second))
                        continue;
                    at.emplace_back(i, end);
                    from = end;
                    found = true;
                    break;
                }
                if (!found)
                    return {};
            }
            return at;
        }

        // The selected button: the only one in reverse video, or the only
        // one whose background differs from the others' (which agree) — with
        // two buttons, the only one not on the row's own background. -1 when
        // the screen does not tell.
        int selected_button(const std::vector<Glyph> &g, const std::vector<std::pair<std::size_t, std::size_t>> &at)
        {
            std::vector<std::uint32_t> bg;
            for (const auto &[b, e] : at)
                bg.push_back(g[b].bg);
            auto only = [&](auto pred) -> int
            {
                int hit = -1;
                for (std::size_t i = 0; i < bg.size(); ++i)
                {
                    if (!pred(i))
                        continue;
                    if (hit >= 0)
                        return -1;
                    hit = static_cast<int>(i);
                }
                return hit;
            };
            if (const int r = only([&](std::size_t i)
                                   { return bg[i] == Screen::kReverseBackground; });
                r >= 0)
                return r;
            if (bg.size() == 2)
            {
                // The row's own background: its most common one (default, or
                // the colour a dialog paints its rows with).
                std::vector<std::pair<std::uint32_t, std::size_t>> count;
                for (const auto &gl : g)
                {
                    auto it = std::find_if(count.begin(), count.end(), [&](const auto &c)
                                           { return c.first == gl.bg; });
                    if (it == count.end())
                        count.emplace_back(gl.bg, 1);
                    else
                        ++it->second;
                }
                const std::uint32_t row_bg =
                    std::max_element(count.begin(), count.end(), [](const auto &a, const auto &b)
                                     { return a.second < b.second; })
                        ->first;
                return only([&](std::size_t i)
                            { return bg[i] != row_bg; });
            }
            for (std::size_t i = 0; i < bg.size(); ++i)
            {
                std::uint32_t rest = 0;
                bool agree = true, first = true;
                for (std::size_t k = 0; k < bg.size() && agree; ++k)
                {
                    if (k == i)
                        continue;
                    agree = first || bg[k] == rest;
                    rest = bg[k];
                    first = false;
                }
                if (agree && bg[i] != rest)
                    return static_cast<int>(i);
            }
            return -1;
        }

        std::optional<DetectedPrompt> detect_buttons(const std::vector<std::string> &rows,
                                                     const std::vector<std::vector<std::uint32_t>> &backgrounds,
                                                     const ButtonsRule &rule)
        {
            std::regex question_re;
            try
            {
                question_re = std::regex(rule.question);
            }
            catch (const std::regex_error &)
            {
                return std::nullopt;
            }
            std::vector<std::vector<std::u32string>> sets;
            for (const auto &set : rule.sets)
            {
                auto &s32 = sets.emplace_back();
                for (const auto &l : set)
                    s32.push_back(to_utf32(l));
            }
            // The bottom-most row holding a whole set (a dialog drawn over
            // the screen may sit anywhere on it).
            for (int r = static_cast<int>(rows.size()) - 1; r >= 0; --r)
            {
                const auto *bgs = static_cast<std::size_t>(r) < backgrounds.size()
                                      ? &backgrounds[static_cast<std::size_t>(r)]
                                      : nullptr;
                const auto g = glyphs(rows[static_cast<std::size_t>(r)], bgs);
                for (std::size_t si = 0; si < sets.size(); ++si)
                {
                    const auto at = find_buttons(g, sets[si]);
                    if (at.empty())
                        continue;
                    // A box around the buttons (│ … │ or a left bar alone):
                    // the dialog is what lies inside its edges, above them.
                    int left = -1, right = 1 << 30;
                    for (std::size_t k = at.front().first; k-- > 0;)
                    {
                        if (side_border(g[k].cp))
                            left = g[k].col;
                        if (g[k].cp != U' ')
                            break;
                    }
                    for (std::size_t k = at.back().second; k < g.size(); ++k)
                    {
                        if (side_border(g[k].cp))
                            right = g[k].col;
                        if (g[k].cp != U' ')
                            break;
                    }
                    const bool boxed = left >= 0;
                    // A box with no right edge may have a panel beside it on
                    // the same rows (OpenCode's sidebar): it ends where that
                    // panel starts.
                    if (boxed && right == 1 << 30)
                    {
                        auto edge = [&](int row)
                        {
                            for (const auto &gl : glyphs(rows[static_cast<std::size_t>(row)], nullptr))
                            {
                                if (gl.col >= left)
                                    return gl.col == left && side_border(gl.cp);
                            }
                            return false;
                        };
                        int top = r, bottom = r;
                        while (top > 0 && edge(top - 1))
                            --top;
                        while (bottom + 1 < static_cast<int>(rows.size()) && edge(bottom + 1))
                            ++bottom;
                        if (const int col = side_panel_column(cell_rows(
                                std::vector<std::string>(rows.begin() + top, rows.begin() + bottom + 1)));
                            col > left)
                            right = col;
                    }
                    // A row of the dialog: the text between its edges, or ""
                    // with *outside set when the row is past the box's edge.
                    auto inside = [&](int row, bool *outside) -> std::string
                    {
                        const auto rg = glyphs(rows[static_cast<std::size_t>(row)], nullptr);
                        *outside = false;
                        if (!boxed)
                            return trim(rows[static_cast<std::size_t>(row)]);
                        std::u32string t;
                        bool edge = false;
                        for (const auto &gl : rg)
                        {
                            if (gl.col == left)
                                edge = side_border(gl.cp);
                            else if (gl.col > left && gl.col < right)
                                t.push_back(gl.cp);
                        }
                        *outside = !edge;
                        return trim(to_utf8(t));
                    };
                    // In a box the question may be anywhere up its edge (a
                    // diff in OpenCode's grows past context_rows); without
                    // one, only within context_rows.
                    int q = -1;
                    int seen = 0;
                    for (int k = r - 1; k >= 0 && (boxed || seen <= rule.context_rows); --k)
                    {
                        bool outside = false;
                        const std::string t = inside(k, &outside);
                        if (outside)
                            break;
                        if (t.empty())
                            continue;
                        if (is_rule_row(phone_row(t)))
                            break;
                        ++seen;
                        if (std::regex_search(t, question_re))
                        {
                            q = k;
                            break;
                        }
                    }
                    if (q < 0)
                        continue;
                    DetectedPrompt p;
                    p.kind = "buttons";
                    bool outside = false;
                    p.question = phone_row(inside(q, &outside));
                    for (int k = q + 1; k < r; ++k)
                    {
                        const std::string t = phone_row(inside(k, &outside));
                        if (!t.empty())
                            p.detail.push_back(t);
                    }
                    // The top of the dialog says what is asked ("→ Edit
                    // calc.py" above its diff).
                    if (static_cast<int>(p.detail.size()) > rule.context_rows)
                        p.detail.resize(static_cast<std::size_t>(rule.context_rows));
                    p.labels = rule.sets[si];
                    for (const auto &l : p.labels)
                    {
                        const auto key = std::find_if(rule.keys.begin(), rule.keys.end(),
                                                      [&](const auto &kv)
                                                      { return kv.first == l; });
                        if (key == rule.keys.end())
                        {
                            p.keys.clear();
                            break;
                        }
                        p.keys.push_back(key->second);
                    }
                    p.cursor = selected_button(g, at);
                    finish(p);
                    return p;
                }
            }
            return std::nullopt;
        }
    } // namespace

    std::optional<DetectedPrompt> parse_yes_no(const ScreenScan &scan, const AskRules &rules)
    {
        if (!rules.yes_no.enabled)
            return std::nullopt;
        std::vector<std::string> norm;
        norm.reserve(scan.rows.size());
        for (const auto &r : scan.rows)
            norm.push_back(phone_row(r));
        return detect_yes_no(norm, scan.cursor_row, rules.yes_no);
    }

    std::optional<DetectedPrompt> parse_menu(const ScreenScan &scan, const AskRules &rules)
    {
        if (!rules.menu.enabled)
            return std::nullopt;
        std::vector<std::string> norm;
        norm.reserve(scan.rows.size());
        for (const auto &r : scan.rows)
            norm.push_back(phone_row(r));
        return detect_menu(scan.rows, norm, screen_columns(scan), rules.menu);
    }

    std::optional<DetectedPrompt> parse_buttons(const ScreenScan &scan, const AskRules &rules)
    {
        if (!rules.buttons.enabled)
            return std::nullopt;
        return detect_buttons(scan.rows, scan.backgrounds, rules.buttons);
    }

    DetectedPrompt unnamed_secret(const std::vector<std::string> &rows, int cursor_row)
    {
        return field_prompt("secret", rows, std::clamp(cursor_row, 0, static_cast<int>(rows.size())), "Hidden input");
    }

    static std::optional<DetectedPrompt> parse_prompt(const ScreenScan &scan, const AskRules &rules)
    {
        if (rules.parser_list)
        {
            for (const auto &name : rules.parsers)
            {
                const PromptParser *parser = find_prompt_parser(name);
                if (!parser)
                    continue;
                if (auto p = parser->parse(scan, rules))
                    return p;
            }
            return std::nullopt;
        }
        if (auto p = parse_menu(scan, rules))
            return p;
        if (auto p = parse_buttons(scan, rules))
            return p;
        return parse_yes_no(scan, rules);
    }

    std::optional<DetectedPrompt> detect_prompt(const std::vector<std::string> &rows, int cursor_row,
                                                const AskRules &rules,
                                                const std::vector<std::vector<std::uint32_t>> &backgrounds,
                                                const DetectedPrompt *open, HiddenInput hidden,
                                                const std::vector<bool> &wrapped)
    {
        // A question that names a password first: a list above it ("1) ...")
        // must not be taken for its answers. One that only hides its input
        // last: "Continue? [y/N]" read with echo off is still a yes or no.
        if (auto p = detect_secret(rows, cursor_row, rules.secret, hidden, wrapped, /*named*/ true))
            return p;
        if (auto p = parse_prompt(ScreenScan{rows, cursor_row, backgrounds, open}, rules))
            return p;
        if (rules.text.enabled && hidden != HiddenInput::Line && cursor_row >= 0 &&
            cursor_row < static_cast<int>(rows.size()))
        {
            int at = cursor_row;
            std::string row = question_row(rows, wrapped, at);
            if (!row.empty() && row_matches(row, rules.text))
                return field_prompt("text", rows, at, std::move(row));
        }
        return detect_secret(rows, cursor_row, rules.secret, hidden, wrapped, /*named*/ false);
    }

    std::vector<std::string> answer_keys(const DetectedPrompt &p, std::size_t index,
                                         const AskRules &rules, bool line_input)
    {
        if (index >= p.labels.size() || p.text_only)
            return {};
        // A line-oriented choice list: the number, and Enter when the
        // terminal reads whole lines. The parser stores the digits in keys.
        if (p.kind == "line")
        {
            std::string keys = index < p.keys.size() ? p.keys[index] : std::to_string(index + 1);
            if (line_input && (keys.empty() || keys.back() != '\r'))
                keys.push_back('\r');
            return {keys};
        }
        if (p.kind == "yes_no")
        {
            std::string keys = index < p.keys.size() ? p.keys[index] : index == 0 ? rules.yes_no.yes
                                                                                  : rules.yes_no.no;
            if ((line_input || rules.yes_no.enter_always) && keys.back() != '\r')
                keys += "\r";
            return {keys};
        }
        if (p.kind == "buttons")
        {
            if (index < p.keys.size())
                return {p.keys[index]};
            if (p.cursor < 0)
                return {}; // which button is selected is not on the screen
            std::vector<std::string> out;
            const int delta = static_cast<int>(index) - p.cursor;
            for (int i = 0; i < (delta < 0 ? -delta : delta); ++i)
                out.push_back(delta > 0 ? "\x1b[C" : "\x1b[D");
            out.push_back("\r");
            return out;
        }
        // Keys a parser read off the screen for this option (crush: its
        // digit, then Enter) win over the profile's rule.
        if (index < p.keys.size() && !p.keys[index].empty())
        {
            if (p.number_moves)
                return {p.keys[index], "\r"};
            return {p.keys[index]};
        }
        if (rules.menu.answer == "arrows")
        {
            if (p.cursor < 0)
                return {};
            std::vector<std::string> out;
            const int delta = static_cast<int>(index) - p.cursor;
            for (int i = 0; i < (delta < 0 ? -delta : delta); ++i)
                out.push_back(delta > 0 ? "\x1b[B" : "\x1b[A");
            if (!p.text_opens_on_move || static_cast<int>(index) != p.text_option)
                out.push_back("\r");
            return out;
        }
        std::string spec = rules.menu.answer;
        const auto at = spec.find("{n}");
        if (at == std::string::npos)
            return {};
        spec.replace(at, 3, std::to_string(index + 1));
        auto keys = decode_keys(spec);
        if (!keys || keys->empty())
            return {};
        // Beside a box, the number only moves the selection there (the box
        // shows that option's preview): Enter, its own key, picks it.
        if (p.panel || p.number_moves)
            return {*keys, "\r"};
        return {*keys};
    }

    void keep_text_option(DetectedPrompt &p, const std::optional<DetectedPrompt> &before)
    {
        if (p.text_option >= 0 || !before || before->text_option < 0 || p.cursor != before->text_option ||
            p.form != before->form || p.active_tab != before->active_tab ||
            p.kind != before->kind || p.question != before->question || p.labels.size() != before->labels.size())
            return;
        for (std::size_t i = 0; i < p.labels.size(); ++i)
        {
            if (static_cast<int>(i) != before->text_option && p.labels[i] != before->labels[i])
                return;
        }
        p.text_option = before->text_option;
    }

    std::vector<std::string> answer_keys_multi(const DetectedPrompt &p, const std::vector<std::size_t> &chosen,
                                               const AskRules &rules)
    {
        // Numbered multi-select (OpenCode): each digit toggles that option
        // wherever the highlight is, then submit_keys confirms.
        if (p.digit_toggle)
        {
            if (!p.multi || p.text_only || p.labels.empty() || p.checked.size() != p.labels.size() ||
                p.submit_keys.empty())
                return {};
            for (const std::size_t c : chosen)
            {
                if (c >= p.labels.size())
                    return {};
            }
            std::vector<std::string> out;
            for (std::size_t i = 0; i < p.labels.size(); ++i)
            {
                const bool want = std::find(chosen.begin(), chosen.end(), i) != chosen.end();
                if (want != p.checked[i])
                {
                    out.push_back(std::to_string(i + 1));
                    if (!p.toggle_keys.empty())
                        out.push_back(p.toggle_keys);
                }
            }
            out.insert(out.end(), p.submit_keys.begin(), p.submit_keys.end());
            return out;
        }
        if (!p.multi || p.submit < 0 || p.cursor < 0 || p.labels.empty() || p.checked.size() != p.labels.size())
            return {};
        for (const std::size_t c : chosen)
        {
            if (c >= p.labels.size())
                return {};
        }
        std::vector<std::string> out;
        int at = p.cursor;
        auto move_to = [&](int row)
        {
            for (; at < row; ++at)
                out.push_back("\x1b[B");
            for (; at > row; --at)
                out.push_back("\x1b[A");
        };
        for (std::size_t i = 0; i < p.labels.size(); ++i)
        {
            const bool want = std::find(chosen.begin(), chosen.end(), i) != chosen.end();
            if (want == p.checked[i])
                continue;
            move_to(static_cast<int>(i));
            out.push_back(p.toggle_keys.empty() ? rules.menu.toggle : p.toggle_keys);
        }
        move_to(p.submit);
        out.push_back("\r");
        return out;
    }

    std::string signature_row(const std::string &row)
    {
        // A spinner first: braille dots (U+2800-28FF) or Claude's ✢ ✳ ✶ ✻ ✽.
        const std::size_t at = row.find_first_not_of(' ');
        if (at == std::string::npos)
            return {};
        const std::string_view lead = std::string_view(row).substr(at, 3);
        if (lead.size() == 3 && lead[0] == '\xE2' &&
            (lead[1] == '\xA0' || lead[1] == '\xA1' || lead[1] == '\xA2' || lead[1] == '\xA3' ||
             lead == "\xE2\x9C\xA2" || lead == "\xE2\x9C\xB3" || lead == "\xE2\x9C\xB6" ||
             lead == "\xE2\x9C\xBB" || lead == "\xE2\x9C\xBD"))
            return {};
        // Elapsed times and token counts: "12s", "1m 5s", "350ms", "2.1k tokens".
        static const std::regex ticking(
            "\\b[0-9]+(\\.[0-9]+)?(ms|s|m|h|sec|secs|min|mins)\\b|\\b[0-9][0-9.,]*k? tokens\\b");
        if (row.size() > 512)
            return row; // std::regex on long rows is costly; a ticker is short
        return std::regex_replace(row, ticking, "#");
    }

} // namespace yrun
