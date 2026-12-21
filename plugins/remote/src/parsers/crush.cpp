// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Crush's screen (charmbracelet/crush; layouts read from 0.98.1).
//
// Its question tool draws a form in the editor area: one tab per question
// and, with several, a Confirm tab last (rounded tabs; the active one has an
// open bottom edge). A tab is a " ? " badge with the question, its
// description, then one of
//
//   single choice  unnumbered options, "┃ " before the highlighted one, and
//                  "> Something else?" last: a field for typed text;
//   multi choice   the same, with "○" / "◉" before each option;
//   yes/no         "Yes" and "No" buttons, the highlight a background colour;
//   free text      a field ("┃ Type your answer...");
//   Confirm        a summary ("• Fruit: Banana") and "Yup!" / "Not yet".
//
// Keys follow the dialog's code. A digit only moves the highlight; Enter
// answers and moves to the next tab. On a multi choice a digit toggles its
// option, then Enter. "Something else?" is reached by wrapping up from the
// first option, which focuses its field: the phone's next message is typed
// there (the same rule as Claude's "Type something."). On a yes/no tab, y and
// n answer one thing but the form keeps the highlighted button, so the card
// moves the highlight (Right) and presses Enter. Free text is a text card:
// the answer, like any message, is typed into the field. A form that is not
// focused (its badge greyed out) gets no card: keys would go to the chat.
//
// On a wide screen (120×30 and up) the sidebar shares the rows, 32 columns
// from the right edge; rows are cut there. Crush's other dialogs (Allow /
// Allow for Session / Deny, the init question) are the shared buttons reader
// with crush.json's button sets.
#include "parser.h"

#include "common.h"
#include "screen.h"

#include <algorithm>

namespace yrun
{
    namespace
    {
        // internal/ui/model/ui.go: sidebarWidth and the compact breakpoints.
        constexpr int kSidebarWidth = 32;
        constexpr int kCompactCols = 120;
        constexpr int kCompactRows = 30;

        // A row by screen column: one code point per column, 0 after a wide one.
        using Cols = std::u32string;

        Cols columns_of(const std::string &row, int edge)
        {
            Cols out;
            for (const char32_t cp : to_utf32(row))
            {
                const int w = std::max(cell_width(cp), 1);
                if (static_cast<int>(out.size()) + w > edge)
                    break;
                out.push_back(cp);
                if (w == 2)
                    out.push_back(0);
            }
            while (!out.empty() && out.back() == U' ')
                out.pop_back();
            return out;
        }

        char32_t at(const Cols &c, int col)
        {
            return col >= 0 && col < static_cast<int>(c.size()) ? c[static_cast<std::size_t>(col)] : U' ';
        }

        void put_utf8(std::string &out, char32_t cp)
        {
            if (cp < 0x80)
                out.push_back(static_cast<char>(cp));
            else if (cp < 0x800)
            {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp < 0x10000)
            {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else
            {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }

        // The text from column `from` on, trimmed.
        std::string text(const Cols &c, int from = 0)
        {
            std::string out;
            for (std::size_t i = static_cast<std::size_t>(std::max(from, 0)); i < c.size(); ++i)
            {
                if (c[i] != 0)
                    put_utf8(out, c[i]);
            }
            return trim(out);
        }

        // The background of the cell at `col` on row `r`; 0 when not known.
        std::uint32_t bg_at(const ScreenScan &scan, int r, int col)
        {
            if (r < 0 || static_cast<std::size_t>(r) >= scan.backgrounds.size())
                return 0;
            const auto &bgs = scan.backgrounds[static_cast<std::size_t>(r)];
            int x = 0;
            std::size_t k = 0;
            for (const char32_t cp : to_utf32(scan.rows[static_cast<std::size_t>(r)]))
            {
                const int w = std::max(cell_width(cp), 1);
                if (col < x + w)
                    return k < bgs.size() ? bgs[k] : 0;
                x += w;
                ++k;
            }
            return k < bgs.size() && col - x < static_cast<int>(bgs.size() - k) ? bgs[k + static_cast<std::size_t>(col - x)]
                                                                                : 0;
        }

        // How colourful a background is: crush paints the highlighted button
        // and the focused badge in its accent colours, the rest in greys.
        // -1: the default background, reverse video, or not known.
        int chroma(std::uint32_t bg)
        {
            static const int kLevels[] = {0, 95, 135, 175, 215, 255}; // xterm's colour cube
            int r = 0, g = 0, b = 0;
            switch (bg >> 24)
            {
            case 0x02:
                r = static_cast<int>((bg >> 16) & 0xFF);
                g = static_cast<int>((bg >> 8) & 0xFF);
                b = static_cast<int>(bg & 0xFF);
                break;
            case 0x01:
            {
                const int i = static_cast<int>(bg & 0xFF);
                if (i >= 232)
                    return 0; // the grey ramp
                if (i < 16)
                    return i % 8 >= 1 && i % 8 <= 6 ? 255 : 0; // red … cyan; black, white, greys
                r = kLevels[(i - 16) / 36];
                g = kLevels[(i - 16) / 6 % 6];
                b = kLevels[(i - 16) % 6];
                break;
            }
            default:
                return -1;
            }
            return std::max({r, g, b}) - std::min({r, g, b});
        }

        constexpr int kColourful = 48;

        // " ? " badge, a margin, the question: the '?' column, or -1.
        int badge_col(const Cols &c)
        {
            std::size_t i = 0;
            while (i < c.size() && c[i] == U' ')
                ++i;
            if (i == 0 || i + 3 >= c.size() || c[i] != U'?' || c[i + 1] != U' ' || c[i + 2] != U' ' ||
                c[i + 3] == U' ')
                return -1;
            return static_cast<int>(i);
        }

        // "Question 2 of 4" from the tab row above the badge row `h` (its top
        // edge 4 rows up); "" on the Confirm tab, or without tabs. `form`: the
        // tab labels, the same on every tab of the form.
        std::string tab_position(const std::vector<Cols> &rows, int h, DetectedPrompt &p)
        {
            if (h < 4)
                return {};
            const Cols &top = rows[static_cast<std::size_t>(h - 4)];
            const Cols &bottom = rows[static_cast<std::size_t>(h - 2)];
            std::vector<int> starts;
            for (std::size_t c = 0; c < top.size(); ++c)
            {
                if (top[c] == U'\u256D') // ╭
                    starts.push_back(static_cast<int>(c));
            }
            // Tabs are shown for two questions and up, plus Confirm.
            if (starts.size() < 3 || at(rows[static_cast<std::size_t>(h - 3)], starts[0]) != U'\u2502') // │
                return {};
            int active = -1;
            for (std::size_t i = 0; i < starts.size(); ++i)
            {
                if (at(bottom, starts[i] + 1) != U' ') // closed: "┴───┴"
                    continue;
                if (active >= 0)
                    return {};
                active = static_cast<int>(i);
            }
            for (const char32_t ch : rows[static_cast<std::size_t>(h - 3)])
            {
                if (ch != 0)
                    put_utf8(p.form, ch == U'\u2502' ? U'\x1e' : ch); // │ between labels
            }
            const int questions = static_cast<int>(starts.size()) - 1;
            if (active < 0 || active >= questions)
                return {};
            p.active_tab = active;
            return "Question " + std::to_string(active + 1) + " of " + std::to_string(questions);
        }

        // Words separated by two spaces or more, with their columns:
        // "   Yes       No" → (3, "Yes"), (13, "No").
        std::vector<std::pair<int, std::string>> tokens(const Cols &c)
        {
            std::vector<std::pair<int, std::string>> out;
            int start = -1;
            int spaces = 0;
            for (int i = 0; i <= static_cast<int>(c.size()); ++i)
            {
                const char32_t ch = at(c, i);
                if (i < static_cast<int>(c.size()) && ch != U' ')
                {
                    if (start < 0)
                        start = i;
                    spaces = 0;
                    continue;
                }
                ++spaces;
                if (start >= 0 && (spaces >= 2 || i == static_cast<int>(c.size())))
                {
                    Cols word(c.begin() + start, c.begin() + i - (spaces - 1));
                    out.emplace_back(start, text(word));
                    start = -1;
                }
            }
            return out;
        }

        // A row of the choice list: the bar column ("┃" or blank), a space,
        // then text two columns in.
        bool item_row(const Cols &c, int x0)
        {
            const char32_t bar = at(c, x0);
            return (bar == U'\u2503' || bar == U' ') && at(c, x0 + 1) == U' ' && at(c, x0 + 2) != U' ' &&
                   at(c, x0 + 2) != 0;
        }

        bool fill_in_row(const Cols &c, int x0)
        {
            return item_row(c, x0) && at(c, x0 + 2) == U'>' && at(c, x0 + 3) == U' ';
        }

        struct Choice
        {
            std::string label;
            std::string description; // the rows under it, not indented like the label
            bool highlighted = false;
            int box = -1; // multi choice: 1 ◉, 0 ○
        };

        Choice read_choice(const std::vector<Cols> &rows, const std::vector<int> &block, int x0)
        {
            Choice ch;
            const Cols &first = rows[static_cast<std::size_t>(block.front())];
            ch.highlighted = at(first, x0) == U'\u2503';
            int from = x0 + 2;
            if ((at(first, from) == U'\u25C9' || at(first, from) == U'\u25CB') && at(first, from + 1) == U' ')
            {
                ch.box = at(first, from) == U'\u25C9' ? 1 : 0;
                from += 2;
            }
            ch.label = text(first, from);
            for (std::size_t k = 1; k < block.size(); ++k)
            {
                const Cols &row = rows[static_cast<std::size_t>(block[k])];
                if (at(row, x0 + 2) == U'>' && at(row, x0 + 3) == U' ')
                    continue; // a note under the option
                if (ch.box >= 0 && at(row, x0 + 2) == U' ' && at(row, x0 + 3) == U' ')
                    ch.label += " " + text(row, from); // the label, wrapped
                else
                    ch.description += (ch.description.empty() ? "" : " ") + text(row, x0 + 2);
            }
            return ch;
        }

        std::optional<DetectedPrompt> question_form(const ScreenScan &scan)
        {
            int cols = 0;
            for (const auto &bgs : scan.backgrounds)
                cols = std::max(cols, static_cast<int>(bgs.size()));
            if (cols == 0)
            {
                for (const auto &r : scan.rows)
                    cols = std::max(cols, display_width(r));
            }
            const int n = static_cast<int>(scan.rows.size());
            const int edge = cols >= kCompactCols && n >= kCompactRows ? cols - kSidebarWidth : cols;
            std::vector<Cols> rows;
            rows.reserve(scan.rows.size());
            for (const auto &r : scan.rows)
                rows.push_back(columns_of(r, edge));

            // The badge row: the form sits at the bottom, under the chat.
            int h = n - 1;
            int badge = -1;
            for (; h >= 0; --h)
            {
                if ((badge = badge_col(rows[static_cast<std::size_t>(h)])) >= 0)
                    break;
            }
            if (h < 0)
                return std::nullopt;
            if (!scan.backgrounds.empty())
            {
                const int c = chroma(bg_at(scan, h, badge));
                if (c >= 0 && c < kColourful)
                    return std::nullopt; // not focused
            }
            const int x0 = badge - 1;

            DetectedPrompt p;
            p.question = text(rows[static_cast<std::size_t>(h)], badge + 3);
            int r = h + 1;
            for (; r < n && !rows[static_cast<std::size_t>(r)].empty(); ++r)
                p.question += " " + text(rows[static_cast<std::size_t>(r)]); // the question, wrapped
            const int body = r;
            if (const std::string pos = tab_position(rows, h, p); !pos.empty())
                p.detail.push_back(pos);
            auto describe = [&](int from, int to)
            {
                for (int k = from; k < to; ++k)
                {
                    if (!rows[static_cast<std::size_t>(k)].empty())
                        p.detail.push_back(text(rows[static_cast<std::size_t>(k)]));
                }
            };

            // Buttons: yes/no, or the Confirm tab.
            for (int k = body; k < n; ++k)
            {
                const auto words = tokens(rows[static_cast<std::size_t>(k)]);
                if (words.size() < 2 || words[0].first > x0 + 3)
                    continue;
                const bool yes_no = words[0].second == "Yes" && words[1].second == "No";
                const bool confirm = words[0].second == "Yup!" && words[1].second == "Not yet";
                if (!yes_no && !confirm)
                    continue;
                describe(body, k);
                p.kind = "buttons";
                p.labels = {words[0].second, words[1].second};
                const int a = chroma(bg_at(scan, k, words[0].first));
                const int b = chroma(bg_at(scan, k, words[1].first));
                if (a >= 0 && b >= 0 && std::abs(a - b) >= kColourful)
                    p.cursor = a > b ? 0 : 1;
                if (confirm)
                    p.keys = {"y\r", "n\r"}; // y / n select, Enter acts
                else if (p.cursor < 0)
                    return std::nullopt; // which one Enter would take is not on the screen
                else
                {
                    p.keys = {"\x1b[C\r", "\x1b[C\r"}; // Right toggles the highlight
                    p.keys[static_cast<std::size_t>(p.cursor)] = "\r";
                }
                set_prompt_signature(p);
                return p;
            }

            // A choice list ends with its "> Something else?" row.
            int fill = -1;
            for (int k = n - 1; k > body; --k)
            {
                if (fill_in_row(rows[static_cast<std::size_t>(k)], x0) && rows[static_cast<std::size_t>(k - 1)].empty())
                {
                    fill = k;
                    break;
                }
            }
            if (fill < 0)
            {
                // Free text: its field, "┃ " on each row. A text card; the
                // answer (or any message) is typed there, then Enter.
                for (int k = body; k < n; ++k)
                {
                    const Cols &row = rows[static_cast<std::size_t>(k)];
                    if (at(row, x0) != U'\u2503' || at(row, x0 + 1) != U' ')
                        continue;
                    describe(body, k);
                    p.kind = "text";
                    set_prompt_signature(p);
                    return p;
                }
                return std::nullopt;
            }
            int fill_end = fill;
            while (fill_end + 1 < n && !rows[static_cast<std::size_t>(fill_end + 1)].empty())
                ++fill_end;
            const bool typing = scan.cursor_row >= fill && scan.cursor_row <= fill_end;

            // Options upward from it: blocks of rows, one blank row apart.
            std::vector<std::vector<int>> blocks;
            std::vector<int> block;
            for (int k = fill - 2; k >= body; --k) // fill - 1 is the blank row above it
            {
                const Cols &row = rows[static_cast<std::size_t>(k)];
                if (row.empty())
                {
                    if (block.empty())
                        break; // two blank rows: above the list
                    std::reverse(block.begin(), block.end());
                    blocks.insert(blocks.begin(), block);
                    block.clear();
                    continue;
                }
                if (!item_row(row, x0))
                    break; // the description
                block.push_back(k);
            }
            if (!block.empty() || blocks.empty() || blocks.size() > 9)
                return std::nullopt; // not one blank row above the list, or more options than digits
            describe(body, blocks.front().front());

            std::vector<Choice> choices;
            for (const auto &b : blocks)
                choices.push_back(read_choice(rows, b, x0));
            const bool multi = choices.front().box >= 0;
            for (const auto &ch : choices)
            {
                if ((ch.box >= 0) != multi)
                    return std::nullopt;
            }
            const int count = static_cast<int>(choices.size());
            p.kind = "menu";
            p.text_option = count;
            for (int i = 0; i < count; ++i)
            {
                p.labels.push_back(choices[static_cast<std::size_t>(i)].label);
                p.descriptions.push_back(choices[static_cast<std::size_t>(i)].description);
                if (choices[static_cast<std::size_t>(i)].highlighted)
                    p.cursor = i;
            }
            if (multi)
            {
                // Its field takes the digits while focused: typed text goes there.
                if (typing)
                    return std::nullopt;
                p.multi = true;
                for (const auto &ch : choices)
                    p.checked.push_back(ch.box == 1);
                p.digit_toggle = true;
                p.submit_keys = {"\r"};
                set_prompt_signature(p);
                return p;
            }
            p.labels.push_back("Something else?");
            // Down leaves a focused field (to the first option) first: there
            // a digit would be typed into it.
            const std::string leave = typing ? "\x1b[B" : "";
            for (int i = 0; i < count; ++i)
                p.keys.push_back(leave + std::to_string(i + 1) + "\r");
            p.keys.push_back(typing ? leave + "\x1b[A" : "1\x1b[A"); // up from the first option wraps to it
            if (typing)
                p.cursor = count;
            set_prompt_signature(p);
            return p;
        }

        class CrushParser : public PromptParser
        {
        public:
            const char *name() const override { return "crush"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                if (auto form = question_form(scan))
                    return form;
                return parse_buttons(scan, rules);
            }
        };
    } // namespace

    void register_crush_parser() { register_prompt_parser(std::make_unique<CrushParser>()); }

} // namespace yrun
