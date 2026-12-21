// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Line-mode output — see output.h.
#include "output.h"

#include "common.h"
#include "screen.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace yrun
{
    namespace
    {
        constexpr const char *kZwsp = "\xE2\x80\x8B"; // U+200B ZERO WIDTH SPACE

        // A chunk is "binary" when a large share of it is NUL or not UTF-8.
        bool looks_binary(std::string_view chunk)
        {
            if (chunk.size() < 32)
                return false;
            std::size_t nul = 0;
            for (const char c : chunk)
            {
                if (c == '\0')
                    ++nul;
            }
            const std::size_t bad = nul + utf8_invalid_bytes(chunk);
            return bad * 10 > chunk.size() * 3; // > 30 %
        }

        // One UTF-8 code point at s[i] (stray bytes count as one); advances i.
        char32_t next_codepoint(const std::string &s, std::size_t &i)
        {
            const auto c = static_cast<unsigned char>(s[i]);
            const std::size_t n = c < 0x80             ? 1
                                  : (c & 0xE0) == 0xC0 ? 2
                                  : (c & 0xF0) == 0xE0 ? 3
                                  : (c & 0xF8) == 0xF0 ? 4
                                                       : 1;
            if (n == 1 || i + n > s.size())
            {
                ++i;
                return c;
            }
            char32_t cp = n == 2 ? (c & 0x1F) : n == 3 ? (c & 0x0F)
                                                       : (c & 0x07);
            for (std::size_t k = 1; k < n; ++k)
                cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
            i += n;
            return cp;
        }

        void replace_all(std::string &s, std::string_view from, std::string_view to)
        {
            std::size_t pos = 0;
            while ((pos = s.find(from, pos)) != std::string::npos)
            {
                s.replace(pos, from.size(), to);
                pos += to.size();
            }
        }

        // Blank (or whitespace-only, as a line editor's padding is) lines
        // are layout, not content: at most one in a row, none at either end.
        std::vector<std::string> squeeze_blank_lines(std::vector<std::string> lines)
        {
            std::vector<std::string> out;
            out.reserve(lines.size());
            for (auto &l : lines)
            {
                if (l.find_first_not_of(" \t\r\f\v") != std::string::npos)
                    out.push_back(std::move(l));
                else if (!out.empty() && !out.back().empty())
                    out.emplace_back();
            }
            if (!out.empty() && out.back().empty())
                out.pop_back();
            return out;
        }

        // Lines as a terminal `cols` wide shows them: one longer than that
        // continues on the next row (a wide character that does not fit, too;
        // a tab moves to the next stop of 8). cols <= 0: unchanged.
        std::vector<std::string> terminal_rows(std::vector<std::string> lines, int cols)
        {
            if (cols <= 0)
                return lines;
            std::vector<std::string> out;
            out.reserve(lines.size());
            for (auto &line : lines)
            {
                if (static_cast<int>(line.size()) <= cols)
                {
                    out.push_back(std::move(line)); // bytes >= columns: fits
                    continue;
                }
                std::u32string row;
                int col = 0;
                for (const char32_t cp : to_utf32(line))
                {
                    const int w = cp == U'\t' ? 8 - col % 8 : cell_width(cp);
                    if (col > 0 && col + w > cols)
                    {
                        out.push_back(to_utf8(row));
                        row.clear();
                        col = 0;
                    }
                    row.push_back(cp);
                    col += cp == U'\t' ? 8 - col % 8 : w;
                }
                out.push_back(to_utf8(row));
            }
            return out;
        }

        // A CSI count or position as atoi reads it (the leading digits, at
        // least 1), capped: a terminal stops the cursor at its margin, and
        // "\x1b[2147483647C" must not pad a line with that many spaces.
        int csi_number(const std::string &s, int cap)
        {
            int v = 0;
            for (const char ch : s)
            {
                if (ch < '0' || ch > '9')
                    break;
                v = v * 10 + (ch - '0');
                if (v >= cap)
                    return cap;
            }
            return std::max(1, v);
        }
    } // namespace

    // ---------------------------------------------------------------------------
    // TermSanitizer
    // ---------------------------------------------------------------------------

    void TermSanitizer::finish_line(std::vector<std::string> &out)
    {
        // A blank line waits for the next text: a line editor that reserves
        // rows below its prompt (prompt_toolkit) prints newlines, then moves
        // back up over them.
        // A row the cursor went back up to (a redraw) is mirrored again only
        // when its text changed.
        std::string line = utf8_sanitize(line_);
        const bool blank = line.find_first_not_of(' ') == std::string::npos; // or only spaces
        if (up_ > 0)
        {
            std::string &row = recent_[recent_.size() - up_];
            --up_;
            if (!blank && row != line)
            {
                row = line; // what that row shows now
                out.push_back(std::move(line));
            }
        }
        else if (blank)
            held_blank_ = std::min<std::size_t>(held_blank_ + 1, 10000);
        else
        {
            for (; held_blank_ > 0; --held_blank_)
                emit_line(out, std::string{});
            emit_line(out, std::move(line));
        }
        line_.clear();
        cr_pending_ = false;
        col_ = 0;
        row_start_ = 0;
    }

    void TermSanitizer::emit_line(std::vector<std::string> &out, std::string line)
    {
        recent_.push_back(line);
        if (recent_.size() > kRecentLines)
            recent_.pop_front();
        out.push_back(std::move(line));
    }

    std::string TermSanitizer::take_partial(std::size_t keep_suffix)
    {
        const std::size_t n = line_.size() - std::min(keep_suffix, line_.size());
        std::string p = utf8_sanitize(line_.substr(0, n));
        line_.erase(0, n);
        row_start_ = row_start_ > n ? row_start_ - n : 0; // the cursor stays put
        cr_pending_ = false;
        return p;
    }

    // Called after each printable byte joined line_. A character that does
    // not fit in the row wraps (the terminal's auto-margin) and starts a new
    // row; a full row alone does not — a CR there rewrites that row. With
    // the width unknown nothing wraps, but the column still counts (tabs).
    void TermSanitizer::advance_column(unsigned char c)
    {
        if (c >= 0x80 && c < 0xC0)
        {
            if (cp_left_ == 0)
                return; // stray continuation byte
            cp_ = (cp_ << 6) | (c & 0x3F);
            if (--cp_left_ > 0)
                return;
        }
        else if (c >= 0xC0)
        {
            cp_len_ = c >= 0xF0 ? 4 : c >= 0xE0 ? 3
                                                : 2;
            cp_left_ = cp_len_ - 1;
            cp_ = c & (0x7F >> cp_len_);
            return;
        }
        else
        {
            cp_ = c;
            cp_len_ = 1;
            cp_left_ = 0;
        }
        const int w = cell_width(cp_);
        if (cols_ > 0 && col_ > 0 && col_ + w > cols_)
        {
            const auto len = static_cast<std::size_t>(cp_len_);
            row_start_ = line_.size() >= len ? line_.size() - len : 0;
            col_ = 0;
            line_feed(); // the wrap moved the cursor down a row
        }
        col_ += w;
    }

    // The cursor went down a row (rendered output only): it stays on the
    // last one, where the screen scrolls instead.
    void TermSanitizer::line_feed()
    {
        if (rendered_)
            row_ = rows_ > 0 ? std::min(row_ + 1, rows_) : row_ + 1;
    }

    // Up over blank lines not yet emitted: they were reserved, not output.
    // Further up are rows already mirrored, which a redraw may rewrite.
    void TermSanitizer::move_up(std::size_t n)
    {
        const std::size_t reserved = std::min(held_blank_, n);
        held_blank_ -= reserved;
        if (const std::size_t more = n - reserved; more > 0)
        {
            up_ = std::min(up_ + more, recent_.size());
            if (line_.find_first_not_of(' ') == std::string::npos)
            {
                line_.clear();
                row_start_ = 0;
            }
        }
    }

    void TermSanitizer::csi_final(char final_byte, std::vector<std::string> &out)
    {
        // Private-mode set/reset of the alternate screen buffer.
        if ((final_byte == 'h' || final_byte == 'l') && !csi_.empty() && csi_[0] == '?')
        {
            for (const auto &p : split(csi_.substr(1), ';'))
            {
                if (p == "1049" || p == "47" || p == "1047")
                    alt_ = (final_byte == 'h');
            }
            return;
        }
        // Erase in line: 1 (to start) and 2 (whole line) wipe the cursor's
        // row; 0 (to end) is a no-op because our cursor is always at the end.
        if (final_byte == 'K' && (csi_ == "1" || csi_ == "2"))
        {
            line_.resize(row_start_);
            return;
        }
        // The cursor stops at the right margin (the last column, 0-based),
        // or at the line cap when the width is unknown.
        const int last_col = cols_ > 0 ? cols_ - 1 : static_cast<int>(kMaxLineBytes);
        const int n = csi_number(csi_, static_cast<int>(kMaxLineBytes));
        // Forward from the start of the row: what follows is written there.
        if (final_byte == 'C' && cr_pending_)
        {
            col_ = std::min(col_ + n, last_col);
            return;
        }
        if (rendered_)
        {
            // A rendering terminal writes a run of spaces as a cursor step.
            if (final_byte == 'C')
            {
                const int step = std::min(n, std::max(0, last_col - col_));
                line_.append(static_cast<std::size_t>(step), ' ');
                col_ += step;
                return;
            }
            // CUP / HVP (row;col) and VPA (row): where the program printed
            // line feeds, blank lines or a carriage return.
            if (final_byte == 'H' || final_byte == 'f' || final_byte == 'd')
            {
                const auto params = split(csi_, ';');
                auto param = [&](std::size_t i, int cap)
                {
                    return i < params.size() && !params[i].empty() ? csi_number(params[i], cap) : 1;
                };
                const int row = param(0, rows_ > 0 ? rows_ : 10000);
                const int col = final_byte == 'd' ? col_ + 1 : param(1, last_col + 1); // 1-based
                if (row > row_)
                {
                    finish_line(out);
                    for (int i = row_ + 1; i < row; ++i)
                        finish_line(out); // blank: held until text follows
                }
                else if (row < row_)
                    move_up(static_cast<std::size_t>(row_ - row));
                row_ = rows_ > 0 ? std::min(row, rows_) : row;
                // The column: a return, then a step right.
                cr_pending_ = true;
                col_ = col - 1;
                return;
            }
        }
        if (final_byte == 'A' || final_byte == 'F')
        {
            move_up(static_cast<std::size_t>(n));
            if (rendered_)
                row_ = std::max(1, row_ - n);
            return;
        }
        // Back to the start of the row (CUB as far as the cursor came, or
        // CHA 1) is a carriage return: a line editor redrawing its prompt.
        if (cols_ > 0 && ((final_byte == 'D' && n >= col_) || (final_byte == 'G' && n <= 1)))
        {
            cr_pending_ = true;
            col_ = 0;
            return;
        }
        // Everything else — cursor motion, colours, scroll regions — is layout
        // that line mode does not reproduce.
    }

    void TermSanitizer::feed(std::string_view bytes, std::vector<std::string> &out)
    {
        // LF, CR and BS move the cursor wherever they come, inside an escape
        // sequence too (as a terminal executes them there).
        auto control = [&](unsigned char c)
        {
            if (c == '\n')
            {
                finish_line(out);
                line_feed();
            }
            else if (c == '\r')
            {
                cr_pending_ = true;
                col_ = 0;
            }
            else if (c == '\b')
            {
                // Drop the last UTF-8 character.
                while (!line_.empty() &&
                       (static_cast<unsigned char>(line_.back()) & 0xC0) == 0x80)
                    line_.pop_back();
                if (!line_.empty())
                    line_.pop_back();
                col_ = std::max(col_ - 1, 0);
                row_start_ = std::min(row_start_, line_.size());
            }
        };
        for (const char ch : bytes)
        {
            const auto c = static_cast<unsigned char>(ch);
            switch (st_)
            {
            case State::Ground:
                if (c == 0x1B)
                {
                    st_ = State::Esc;
                }
                else if (c == '\n' || c == '\r' || c == '\b')
                {
                    control(c);
                }
                else if (c == '\t' || c >= 0x20)
                {
                    if (c == 0x7F)
                        break; // DEL
                    // HT: on to the next stop of 8 (the right margin stops
                    // it). It goes as the spaces the terminal shows: the
                    // phones lay a tab out at stops of their own, and `ls`
                    // aligns its columns with tabs.
                    int tab_stop = (col_ / 8 + 1) * 8;
                    if (cols_ > 0)
                        tab_stop = std::min(tab_stop, cols_ - 1);
                    if (c == '\t' && cr_pending_)
                    {
                        // Only the cursor moves, as with a CUF there.
                        col_ = std::max(col_, tab_stop);
                        break;
                    }
                    if (cr_pending_)
                    {
                        // A bare CR returns to column 0: what follows overwrites
                        // the row. That collapses spinners and progress bars.
                        // The columns a CUF then stepped over are kept (a line
                        // editor's "\r\x1b[3C" back to after its prompt).
                        std::size_t cut = row_start_;
                        int col = 0;
                        while (col < col_ && cut < line_.size())
                        {
                            std::size_t i = cut;
                            col += std::max(cell_width(next_codepoint(line_, i)), 1);
                            cut = i;
                        }
                        line_.resize(cut);
                        if (col < col_)
                            line_.append(static_cast<std::size_t>(col_ - col), ' ');
                        cr_pending_ = false;
                    }
                    if (c == '\t')
                    {
                        if (tab_stop > col_)
                        {
                            line_.append(static_cast<std::size_t>(tab_stop - col_), ' ');
                            col_ = tab_stop;
                        }
                    }
                    else
                    {
                        line_.push_back(ch);
                        advance_column(c);
                    }
                    if (line_.size() >= kMaxLineBytes)
                    {
                        const std::size_t cut = utf8_safe_cut(line_, kMaxLineBytes);
                        std::string rest = line_.substr(cut);
                        line_.resize(cut);
                        // Split for memory only: the cursor has not moved.
                        const int col = col_;
                        const std::size_t row = row_start_ > cut ? row_start_ - cut : 0;
                        finish_line(out);
                        line_ = std::move(rest);
                        col_ = col;
                        row_start_ = row;
                    }
                }
                // Other C0 controls (BEL, NUL, ...) are dropped.
                break;
            case State::Esc:
                if (c == '[')
                {
                    csi_.clear();
                    st_ = State::Csi;
                }
                else if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_')
                {
                    // OSC (titles, hyperlinks, clipboard), DCS, SOS, PM, APC:
                    // the whole string is dropped.
                    st_ = State::Str;
                }
                else if (c == '(' || c == ')' || c == '*' || c == '+' || c == '#' || c == '%')
                {
                    st_ = State::Charset;
                }
                else
                {
                    st_ = State::Ground; // two-byte sequence (ESC 7, ESC =, ...)
                }
                break;
            case State::Charset:
                st_ = State::Ground;
                break;
            case State::Csi:
                if (c >= 0x40 && c <= 0x7E)
                {
                    csi_final(static_cast<char>(c), out);
                    st_ = State::Ground;
                }
                else if (c == 0x18 || c == 0x1A)
                    st_ = State::Ground; // CAN, SUB: the sequence is cancelled
                else if (c == 0x1B)
                    st_ = State::Esc; // a new sequence starts; this one is dropped
                else if (c < 0x20)
                    control(c); // executed; the sequence goes on
                else if (csi_.size() < 64)
                {
                    csi_.push_back(ch);
                }
                break;
            case State::Str:
                if (c == 0x07)
                    st_ = State::Ground; // BEL terminates OSC
                else if (c == 0x1B)
                    st_ = State::StrEsc;
                else if (c == 0x18 || c == 0x1A)
                    st_ = State::Ground; // CAN, SUB: cancelled
                else if (c == '\n')
                {
                    // No string the line view keeps spans lines: this one was
                    // never closed (a stray "ESC ]" in a file being printed),
                    // and it must not swallow everything after it.
                    st_ = State::Ground;
                    control(c);
                }
                break;
            case State::StrEsc:
                st_ = (c == '\\') ? State::Ground : State::Str;
                break;
            }
        }
    }

    // ---------------------------------------------------------------------------
    // Formatting
    // ---------------------------------------------------------------------------

    std::string neutralize(std::string_view text, bool fences)
    {
        std::string s(text);
        if (!fences)
            replace_all(s, "```", std::string("``") + kZwsp + "`");
        replace_all(s, "[[", std::string("[") + kZwsp + "[");
        // A line that starts with "> PRIORITY" would read as a priority banner.
        std::string out;
        out.reserve(s.size());
        for (const auto &line : split(s, '\n'))
        {
            if (starts_with(trim(line), "> PRIORITY"))
                out += kZwsp;
            out += line;
            out.push_back('\n');
        }
        out.pop_back();
        return out;
    }

    std::string group_thousands(std::uint64_t n)
    {
        std::string digits = std::to_string(n);
        std::string out;
        const std::size_t first = digits.size() % 3 == 0 ? 3 : digits.size() % 3;
        out = digits.substr(0, first);
        for (std::size_t i = first; i < digits.size(); i += 3)
        {
            out.push_back(' ');
            out += digits.substr(i, 3);
        }
        return out;
    }

    std::string human_bytes(std::uint64_t n)
    {
        char buf[32];
        if (n >= 1024ull * 1024 * 1024)
            std::snprintf(buf, sizeof(buf), "%.1f GB", static_cast<double>(n) / (1024.0 * 1024 * 1024));
        else if (n >= 1024ull * 1024)
            std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(n) / (1024.0 * 1024));
        else if (n >= 1024)
            std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(n) / 1024.0);
        else
            std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(n));
        return buf;
    }

    std::vector<std::string> format_output(const std::vector<std::string> &lines,
                                           const std::string &agent,
                                           std::size_t cap)
    {
        // Overhead per part: "<agent> · 99/99\n```\n" + "\n```".
        const std::size_t overhead = agent.size() + 24 + 8;
        const std::size_t body_cap = cap > overhead + 64 ? cap - overhead : 64;

        // Neutralise first so the size accounting is honest. Nothing but
        // blank lines: no message.
        std::vector<std::string> clean = squeeze_blank_lines(lines);
        if (clean.empty())
            return {};
        for (auto &l : clean)
            l = neutralize(l);

        std::vector<std::string> bodies;
        std::string cur;
        auto push_cur = [&]
        {
            bodies.push_back(cur);
            cur.clear();
        };
        for (const auto &line : clean)
        {
            std::string_view rest = line;
            // A line longer than a whole part is hard-split at a UTF-8 boundary.
            while (rest.size() > body_cap)
            {
                if (!cur.empty())
                    push_cur();
                const std::size_t cut = std::max<std::size_t>(1, utf8_safe_cut(rest, body_cap));
                cur.assign(rest.substr(0, cut));
                push_cur();
                rest.remove_prefix(cut);
            }
            const std::size_t need = rest.size() + (cur.empty() ? 0 : 1);
            if (cur.size() + need > body_cap && !cur.empty())
                push_cur();
            if (!cur.empty())
                cur.push_back('\n');
            cur.append(rest);
        }
        if (!cur.empty())
            push_cur();

        std::vector<std::string> out;
        const std::size_t n = bodies.size();
        for (std::size_t i = 0; i < n; ++i)
        {
            std::string msg = agent;
            if (n > 1)
                msg += " \xC2\xB7 " + std::to_string(i + 1) + "/" + std::to_string(n);
            msg += "\n```\n" + bodies[i] + "\n```";
            out.push_back(std::move(msg));
        }
        return out;
    }

    std::vector<std::string> result_rows(const std::vector<std::string> &raw,
                                         const std::regex *input_row, bool *cut, const std::regex *echo_row,
                                         bool side_panel)
    {
        if (cut)
            *cut = false;
        std::vector<std::string> rows;
        rows.reserve(raw.size());
        for (const auto &r : raw)
            rows.push_back(phone_row(r));
        auto matches = [&](std::size_t i)
        { return std::regex_search(rows[i], *input_row); };

        std::size_t begin = 0, end = rows.size();
        bool scrolled = false;
        if (input_row)
        {
            // The input box: the last input row, with its rules above it.
            std::size_t input = rows.size();
            for (std::size_t i = rows.size(); i > 0; --i)
            {
                if (matches(i - 1))
                {
                    input = i - 1;
                    break;
                }
            }
            // A distinct echo precedes its closing row (Crush). An old closing
            // row, or none yet, must not complete a newly echoed prompt.
            if (echo_row)
            {
                if (input == rows.size())
                    return {};
                for (std::size_t i = input + 1; i < rows.size(); ++i)
                {
                    if (!is_rule_row(rows[i]) && std::regex_search(rows[i], *echo_row))
                        return {};
                }
            }
            if (input < rows.size())
            {
                end = input;
                while (end > 0 && is_rule_row(rows[end - 1]))
                    --end;
                // The prompt it answers: the input row echoed above the box.
                std::size_t echo = end;
                for (std::size_t i = end; i > 0; --i)
                {
                    if (echo_row ? std::regex_search(rows[i - 1], *echo_row) : matches(i - 1))
                    {
                        echo = i - 1;
                        break;
                    }
                }
                if (echo < end)
                    begin = echo + 1;
                else
                    scrolled = true;
            }
        }
        if (side_panel && begin < end)
        {
            // The answer's rows without the panel beside them.
            const auto cells = cell_rows(std::vector<std::string>(raw.begin() + static_cast<std::ptrdiff_t>(begin),
                                                                  raw.begin() + static_cast<std::ptrdiff_t>(end)));
            if (const int col = side_panel_column(cells); col > 0)
            {
                for (std::size_t i = begin; i < end; ++i)
                {
                    std::u32string left = cells[i - begin].substr(0, static_cast<std::size_t>(col));
                    left.erase(std::remove(left.begin(), left.end(), U'\0'), left.end());
                    rows[i] = phone_row(to_utf8(left));
                }
            }
        }
        std::vector<std::string> out;
        for (std::size_t i = begin; i < end; ++i)
        {
            if (rows[i].empty() && (out.empty() || out.back().empty()))
                continue;
            out.push_back(std::move(rows[i]));
        }
        while (!out.empty() && out.back().empty())
            out.pop_back();
        if (cut)
            *cut = scrolled && !out.empty();
        return out;
    }

    namespace
    {
        std::string ltrim(const std::string &s)
        {
            const auto at = s.find_first_not_of(' ');
            return at == std::string::npos ? std::string{} : s.substr(at);
        }

        // A row that starts something of its own: a list item, a tool or
        // tree line, a table row, a heading or quote.
        bool starts_block(const std::string &row)
        {
            static const char *const kMarks[] = {
                "- ",
                "* ",
                "+ ",
                "> ",
                "#",
                "$ ",
                "\xE2\x80\xA2", // •
                "\xC2\xB7 ",    // ·
                "\xE2\x8F\xBA", // ⏺
                "\xE2\x8E\xBF", // ⎿
                "\xE2\x9D\xAF", // ❯
            };
            const std::string t = ltrim(row);
            for (const char *m : kMarks)
            {
                if (starts_with(t, m))
                    return true;
            }
            std::size_t digits = 0;
            while (digits < t.size() && t[digits] >= '0' && t[digits] <= '9')
                ++digits;
            if (digits > 0 && digits + 1 < t.size() && (t[digits] == '.' || t[digits] == ')') &&
                t[digits + 1] == ' ')
                return true;                                      // "1. item"
            return t.find("\xE2\x94\x82") != std::string::npos || // │ table / box
                   t.find("\xE2\x94\x9C") != std::string::npos || // ├
                   t.find("\xE2\x94\x94") != std::string::npos;   // └
        }

        std::size_t indent(const std::string &row) { return row.size() - ltrim(row).size(); }

        // Where the continuation rows of a paragraph starting with `row` sit:
        // under its text, past a bullet or number.
        std::size_t hang(const std::string &row)
        {
            const std::string t = ltrim(row);
            std::size_t mark = 0;
            if (starts_with(t, "\xE2\x8F\xBA ") || starts_with(t, "\xE2\x80\xA2 ")) // ⏺ •
                mark = 2;
            else if (starts_with(t, "- ") || starts_with(t, "* ") || starts_with(t, "+ "))
                mark = 2;
            else
            {
                std::size_t d = 0;
                while (d < t.size() && t[d] >= '0' && t[d] <= '9')
                    ++d;
                if (d > 0 && d + 1 < t.size() && (t[d] == '.' || t[d] == ')') && t[d + 1] == ' ')
                    mark = d + 2;
            }
            if (mark == 0 && indent(row) >= 4)
                return std::string::npos; // preformatted (code), as markdown reads it: never joined
            return indent(row) + mark;
        }

        // `cur` continues the previous row when the program wrapped there:
        // it sits at the paragraph's hanging indent, starts nothing of its
        // own, and its first word would not have fitted on `prev` within
        // `wrap` columns.
        bool wrapped(const std::string &prev, const std::string &cur, std::size_t hang_at, int wrap)
        {
            if (wrap == 0 || prev.empty() || cur.empty() || starts_block(cur) ||
                indent(cur) != hang_at || prev.find("\xE2\x94\x82") != std::string::npos)
                return false;
            const std::string t = ltrim(cur);
            const std::string word = t.substr(0, t.find(' '));
            return display_width(prev) + 1 + display_width(word) > wrap;
        }

        // Rendered as markdown by the apps: a row that would become a
        // heading or a rule gets a zero-width space in front.
        std::string defuse_markdown(const std::string &line)
        {
            const std::string t = ltrim(line);
            bool rule = t.size() >= 3;
            for (const char c : t)
                rule = rule && (c == t[0] || c == ' ') && (t[0] == '-' || t[0] == '=' || t[0] == '*' || t[0] == '_');
            if (starts_with(t, "#") || rule)
                return line.substr(0, line.size() - t.size()) + kZwsp + t;
            return line;
        }
    } // namespace

    std::string format_result(const std::vector<std::string> &rows, bool cut, std::size_t cap, int cols)
    {
        static const std::string kCut = "\xE2\x80\xA6\n"; // …
        if (rows.empty())
            return {};
        // The width the program wrapped at: its longest row — taken as one
        // only when that reaches most of the terminal (short answers and code
        // were not wrapped).
        int wrap = 0;
        for (const auto &r : rows)
            wrap = std::max(wrap, display_width(r));
        if (wrap < 40 || wrap * 4 < cols * 3)
            wrap = 0;
        std::vector<std::string> lines;
        std::string prev; // the previous row (lines.back() may hold several)
        std::size_t hang_at = 0;
        for (const auto &row : rows)
        {
            if (!lines.empty() && wrapped(prev, row, hang_at, wrap))
                lines.back() += " " + ltrim(row);
            else
            {
                lines.push_back(row);
                hang_at = hang(row);
            }
            prev = row;
        }
        std::string body;
        for (const auto &l : lines)
            body += (body.empty() ? "" : "\n") + defuse_markdown(l);
        body = neutralize(body);
        if (cut)
            body = kCut + body;
        const std::size_t room = cap > kCut.size() + 64 ? cap - kCut.size() : 64;
        if (body.size() > room)
        {
            // Keep the end, from a line start (or a character boundary).
            std::size_t from = body.size() - room;
            const std::size_t nl = body.find('\n', from);
            if (nl != std::string::npos && nl + 1 < body.size())
                from = nl + 1;
            else
                while (from < body.size() && (static_cast<unsigned char>(body[from]) & 0xC0) == 0x80)
                    ++from;
            body = kCut + body.substr(from);
        }
        return body;
    }

    std::vector<std::string> format_answer(const std::string &text, const std::string &agent,
                                           std::size_t cap, std::size_t max_parts)
    {
        std::string body;
        for (const auto &line : squeeze_blank_lines(split(neutralize(utf8_sanitize(trim(text)), /*fences*/ true), '\n')))
            body += (body.empty() ? "" : "\n") + line;
        if (body.empty())
            return {};
        if (body.size() <= cap)
            return {body};

        // Room per part: the header, a closing fence, a reopened fence line.
        const std::size_t overhead = agent.size() + 24 + 8 + 64;
        const std::size_t room = cap > overhead + 256 ? cap - overhead : 256;
        std::vector<std::string> parts;
        std::string cur;
        std::string fence; // the line that opened the code block we are in ("" = none)
        auto close_part = [&]
        {
            if (!fence.empty())
                cur += "\n" + fence.substr(0, fence.find_first_not_of("`~"));
            parts.push_back(std::move(cur));
            cur = fence.empty() ? std::string{} : fence;
        };
        for (const auto &line : split(body, '\n'))
        {
            // The line does not fit: the part ends before it.
            if (!cur.empty() && cur != fence && cur.size() + 1 + line.size() > room)
                close_part();
            // A line longer than a whole part is cut at character boundaries.
            std::string_view rest = line;
            while (true)
            {
                const std::size_t used = cur.size() + (cur.empty() ? 0 : 1);
                const std::size_t avail = room > used + 64 ? room - used : 64;
                if (rest.size() <= avail)
                {
                    cur += (cur.empty() ? "" : "\n") + std::string(rest);
                    break;
                }
                const std::size_t take = std::max<std::size_t>(1, utf8_safe_cut(rest, avail));
                cur += (cur.empty() ? "" : "\n") + std::string(rest.substr(0, take));
                rest.remove_prefix(take);
                close_part();
            }
            // ``` or ~~~ (three or more) opens or closes a code block.
            const std::string t = trim(line);
            if (starts_with(t, "```") || starts_with(t, "~~~"))
            {
                if (fence.empty())
                    fence = t;
                else if (t.find_first_not_of(t[0]) == std::string::npos && t[0] == fence[0])
                    fence.clear();
            }
        }
        if (!cur.empty() && cur != fence)
            parts.push_back(std::move(cur));

        std::size_t omitted = 0;
        if (parts.size() > max_parts)
        {
            for (std::size_t i = max_parts; i < parts.size(); ++i)
                omitted += parts[i].size();
            parts.resize(max_parts);
            parts.back() += "\n\n[\xE2\x80\xA6 " + human_bytes(omitted) +
                            " more of this answer is on the computer]";
        }
        const std::size_t n = parts.size();
        for (std::size_t i = 0; i < n; ++i)
            parts[i] = agent + " \xC2\xB7 " + std::to_string(i + 1) + "/" + std::to_string(n) + "\n\n" + parts[i];
        return parts;
    }

    std::string format_snapshot(const std::vector<std::string> &rows, const std::string &header,
                                std::size_t cap)
    {
        static const std::string kCut = "\xE2\x80\xA6"; // …
        const std::string open = header + "\n```\n";
        const std::string close = "\n```";
        const std::size_t room = cap > open.size() + close.size() + 64 ? cap - open.size() - close.size()
                                                                       : 64;
        // Keep the bottom: that is where a program waits for input.
        std::vector<std::string> kept;
        std::size_t used = 0;
        for (auto it = rows.rbegin(); it != rows.rend(); ++it)
        {
            std::string line = neutralize(*it);
            if (line.size() > room)
                line.resize(utf8_safe_cut(line, room - kCut.size() - 1));
            const std::size_t need = line.size() + 1;
            if (used + need + kCut.size() + 1 > room && !kept.empty())
            {
                kept.push_back(kCut);
                break;
            }
            used += need;
            kept.push_back(std::move(line));
        }
        std::string body;
        for (auto it = kept.rbegin(); it != kept.rend(); ++it)
        {
            if (!body.empty())
                body.push_back('\n');
            body += *it;
        }
        if (body.empty())
            body = "(blank screen)";
        return open + body + close;
    }

    // ---------------------------------------------------------------------------
    // OutputPipeline
    // ---------------------------------------------------------------------------

    OutputPipeline::OutputPipeline(const Profile &profile, std::string agent)
        : profile_(profile), agent_(std::move(agent))
    {
        for (const auto &pat : profile_.redact)
            redact_.emplace_back(pat);
        for (const auto &pat : profile_.line_output.prompt_patterns)
            prompt_patterns_.emplace_back(pat);
    }

    bool OutputPipeline::matches_prompt(const std::string &line) const
    {
        // No prompt is that long, and std::regex (libstdc++) recurses once
        // per character: "^.*[$#%] *$" on a 16 KB partial line can overflow
        // the stack.
        if (line.size() > kMaxPromptBytes)
            return false;
        return !line.empty() && std::any_of(prompt_patterns_.begin(), prompt_patterns_.end(),
                                            [&](const auto &re)
                                            { return std::regex_match(line, re); });
    }

    std::size_t OutputPipeline::prompt_suffix_size(const std::string &line) const
    {
        // Prefer the exact prompt previously observed. A command may print
        // output without a newline, leaving that output immediately before it.
        if (!last_prompt_.empty() && line.ends_with(last_prompt_))
            return last_prompt_.size();
        return matches_prompt(line) ? line.size() : 0;
    }

    void OutputPipeline::cancel_input_echo()
    {
        input_echoes_.clear();
        echo_deadline_ = 0;
    }

    void OutputPipeline::expect_reply()
    {
        if (profile_.line_output.show_prompt_if_empty && !suppressed_ && !san_.alt_screen())
        {
            awaiting_input_reply_ = true;
            input_has_output_ = false;
        }
    }

    bool OutputPipeline::at_command_line(const std::string &row) const
    {
        const std::string prompt = trim(last_prompt_);
        return !prompt.empty() && trim(row).starts_with(prompt);
    }

    void OutputPipeline::on_input(const std::string &text, std::uint64_t now_ms)
    {
        if (!text.empty())
            expect_reply();
        // Screen-based programs have their own input/result boundaries. Raw
        // keys, multiline pastes and oversized input are not guessed here.
        if (!profile_.line_output.strip_input_echo || suppressed_ || san_.alt_screen() ||
            text.empty() || text.find_first_of("\r\n") != std::string::npos ||
            text.size() + san_.partial().size() >= TermSanitizer::kMaxLineBytes)
        {
            cancel_input_echo();
            return;
        }
        if (now_ms >= echo_deadline_ || input_echoes_.size() >= 16)
            cancel_input_echo();
        input_echoes_.push_back({text, san_.partial()});
        echo_deadline_ = now_ms + 5000;
    }

    bool OutputPipeline::pending_echo_partial() const
    {
        if (input_echoes_.empty())
            return false;
        const auto &echo = input_echoes_.front();
        const std::string &partial = san_.partial();
        if (echo.text.starts_with(partial) || (echo.prefix + echo.text).starts_with(partial))
            return true;
        // A prompt drawn after the input was sent, then the start of its
        // echo: what accept_lines() strips once the line ends (PowerShell's
        // first prompt, with PSReadLine still loading behind it).
        const std::size_t from = partial.size() > echo.text.size() ? partial.size() - echo.text.size() : 0;
        for (std::size_t k = partial.size() + 1; k-- > from;)
        {
            if (k > 0 && echo.text.starts_with(std::string_view(partial).substr(k)) &&
                matches_prompt(partial.substr(0, k)))
                return true;
        }
        return false;
    }

    std::string OutputPipeline::redact(const std::string &line) const
    {
        std::string out = line;
        for (const auto &re : redact_)
            out = std::regex_replace(out, re, "[redacted]");
        return out;
    }

    std::string OutputPipeline::redact_text(const std::string &text) const
    {
        if (redact_.empty())
            return text;
        const auto lines = split(text, '\n');
        std::string out;
        for (std::size_t i = 0; i < lines.size(); ++i)
        {
            if (i > 0)
                out += '\n';
            out += redact(lines[i]);
        }
        return out;
    }

    std::vector<std::string> OutputPipeline::redact_rows(const std::vector<std::string> &rows,
                                                         const std::vector<bool> &wrapped) const
    {
        std::vector<std::string> out;
        out.reserve(rows.size());
        for (std::size_t i = 0; i < rows.size();)
        {
            std::size_t last = i; // rows [i, last] are one wrapped line
            while (last + 1 < rows.size() && last < wrapped.size() && wrapped[last])
                ++last;
            if (last == i || redact_.empty())
            {
                for (; i <= last; ++i)
                    out.push_back(redact(rows[i]));
                continue;
            }
            std::string line;
            std::vector<std::size_t> start; // where each row begins in `line`
            for (std::size_t k = i; k <= last; ++k)
            {
                start.push_back(line.size());
                line += rows[k];
            }
            start.push_back(line.size());
            const std::vector<bool> hit = redact_mask(line);
            for (std::size_t k = 0; k + 1 < start.size(); ++k)
            {
                std::string row;
                for (std::size_t b = start[k]; b < start[k + 1]; ++b)
                {
                    if (!hit[b])
                        row += line[b];
                    else if (b == 0 || !hit[b - 1])
                        row += "[redacted]";
                }
                out.push_back(std::move(row));
            }
            i = last + 1;
        }
        return out;
    }

    std::vector<bool> OutputPipeline::redact_mask(const std::string &line) const
    {
        std::vector<bool> hit(line.size(), false);
        for (const auto &re : redact_)
        {
            for (auto m = std::sregex_iterator(line.begin(), line.end(), re); m != std::sregex_iterator(); ++m)
            {
                const auto from = static_cast<std::size_t>(m->position());
                std::fill(hit.begin() + static_cast<std::ptrdiff_t>(from),
                          hit.begin() + static_cast<std::ptrdiff_t>(from + static_cast<std::size_t>(m->length())),
                          true);
            }
        }
        return hit;
    }

    std::vector<std::vector<bool>> OutputPipeline::redact_hits(const std::vector<std::string> &rows,
                                                               const std::vector<bool> &wrapped) const
    {
        std::vector<std::vector<bool>> out(rows.size());
        bool any = false;
        for (std::size_t i = 0; i < rows.size() && !redact_.empty();)
        {
            std::size_t last = i; // rows [i, last] are one wrapped line
            while (last + 1 < rows.size() && last < wrapped.size() && wrapped[last])
                ++last;
            std::string line;
            std::vector<std::size_t> start;
            for (std::size_t k = i; k <= last; ++k)
            {
                start.push_back(line.size());
                line += rows[k];
            }
            start.push_back(line.size());
            const std::vector<bool> hit = redact_mask(line);
            if (std::find(hit.begin(), hit.end(), true) != hit.end())
            {
                any = true;
                for (std::size_t k = i; k <= last; ++k)
                    out[k].assign(hit.begin() + static_cast<std::ptrdiff_t>(start[k - i]),
                                  hit.begin() + static_cast<std::ptrdiff_t>(start[k - i + 1]));
            }
            i = last + 1;
        }
        if (!any)
            out.clear();
        return out;
    }

    std::string OutputPipeline::redact_screen_text(const std::string &text, const std::vector<std::string> &rows,
                                                   const std::vector<std::vector<bool>> &hits) const
    {
        if (hits.empty() || text.empty())
            return redact(text);
        std::vector<bool> hit = redact_mask(text);
        // Where the text is drawn: what is marked there.
        bool drawn = false;
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            const bool marked = i < hits.size() && hits[i].size() == rows[i].size();
            for (std::size_t at = rows[i].find(text); at != std::string::npos; at = rows[i].find(text, at + 1))
            {
                drawn = true;
                for (std::size_t b = 0; marked && b < text.size(); ++b)
                {
                    if (hits[i][at + b])
                        hit[b] = true;
                }
            }
        }
        // Not drawn as such (rows joined, a border cut off): every marked
        // piece it contains.
        for (std::size_t i = 0; !drawn && i < rows.size() && i < hits.size(); ++i)
        {
            const auto &h = hits[i];
            for (std::size_t b = 0; b < h.size() && h.size() == rows[i].size();)
            {
                if (!h[b])
                {
                    ++b;
                    continue;
                }
                std::size_t e = b;
                while (e < h.size() && h[e])
                    ++e;
                const std::string piece = trim(rows[i].substr(b, e - b));
                for (std::size_t at = piece.empty() ? std::string::npos : text.find(piece);
                     at != std::string::npos; at = text.find(piece, at + 1))
                    std::fill(hit.begin() + static_cast<std::ptrdiff_t>(at),
                              hit.begin() + static_cast<std::ptrdiff_t>(at + piece.size()), true);
                b = e;
            }
        }
        std::string out;
        for (std::size_t b = 0; b < text.size(); ++b)
        {
            if (!hit[b])
                out += text[b];
            else if (b == 0 || !hit[b - 1])
                out += "[redacted]";
        }
        return out;
    }

    void OutputPipeline::accept_lines(std::vector<std::string> &lines)
    {
        const std::size_t keep = static_cast<std::size_t>(std::max(profile_.limits.screen_lines, 40));
        for (auto &raw : lines)
        {
            ++generation_;
            if (!input_echoes_.empty() && !raw.empty())
            {
                const auto echo = std::move(input_echoes_.front());
                input_echoes_.pop_front();
                if (raw == echo.text)
                    continue;
                if (raw == echo.prefix + echo.text ||
                    (raw.ends_with(echo.text) && matches_prompt(raw.substr(0, raw.size() - echo.text.size()))))
                {
                    raw.resize(raw.size() - echo.text.size());
                    const auto prompt_size = prompt_suffix_size(raw);
                    if (prompt_size)
                    {
                        last_prompt_ = raw.substr(raw.size() - prompt_size);
                        raw.resize(raw.size() - prompt_size);
                    }
                    if (raw.empty())
                        continue;
                }
                else
                    cancel_input_echo(); // a real output line ends echo matching
            }
            std::string line = redact(raw);
            tail_.push_back(line);
            while (tail_.size() > keep)
                tail_.pop_front();
            if (suppressed_ || san_.alt_screen())
                continue; // the screen is shown as snapshots instead
            // The shell's prompt again, or a blank line: held aside until
            // real output follows (see poll()).
            if (prompt_noise(raw) && held_prompt_.size() < kMaxHeldPrompt)
            {
                held_prompt_.push_back(std::move(line));
                continue;
            }
            if (awaiting_input_reply_ && !trim(raw).empty())
                input_has_output_ = true;
            release_held_prompt();
            add_line(std::move(line));
        }
        lines.clear();
    }

    std::size_t OutputPipeline::body_cap() const
    {
        // "<agent>\n```\n" + body + "\n```", and room for the omission line.
        const std::size_t overhead = agent_.size() + 8 + 96;
        return profile_.limits.message_bytes > overhead + 256 ? profile_.limits.message_bytes - overhead : 256;
    }

    void OutputPipeline::add_line(std::string line)
    {
        // As the message will show it: neutralised (which may grow it), and
        // no single line over half a message, so the last line always fits.
        // Blank lines are layout: at most one in a row, none first (as
        // squeeze_blank_lines), so a run of them neither fills the message
        // nor counts as omitted.
        if (line.find_first_not_of(" \t\r\f\v") == std::string::npos)
        {
            if (batch_.empty() || batch_.last_blank)
                return;
            line.clear();
        }
        batch_.last_blank = line.empty();
        line = neutralize(line);
        const std::size_t cap = body_cap();
        if (line.size() > cap / 2)
        {
            line.resize(utf8_safe_cut(line, cap / 2 - 4));
            line += "\xE2\x80\xA6"; // …
        }
        const std::size_t n = line.size() + 1;
        ++lines_added_;
        const std::size_t max_lines = static_cast<std::size_t>(std::max(2, profile_.limits.message_lines));
        Batch &b = batch_;
        if (b.empty())
            b.started_ms = last_byte_ms_;
        // The head takes the first half (lines and bytes); once it is full
        // or a line has gone to the tail, everything else goes to the tail.
        if (b.tail.empty() && b.omitted_lines == 0 && b.head.size() < max_lines / 2 && b.head_bytes + n <= cap / 2)
        {
            b.head_bytes += n;
            b.head.push_back(std::move(line));
            return;
        }
        b.tail_bytes += n;
        b.tail.push_back(std::move(line));
        // The tail keeps the latest lines: what fell out of it between the
        // head and the tail is only counted.
        const std::size_t tail_lines = max_lines - max_lines / 2;
        const std::size_t tail_room = cap - b.head_bytes;
        while (b.tail.size() > 1 && (b.tail.size() > tail_lines || b.tail_bytes > tail_room))
        {
            const std::size_t out = b.tail.front().size() + 1;
            b.tail_bytes -= out;
            ++b.omitted_lines;
            b.omitted_bytes += out;
            ++stats_.lines_omitted;
            stats_.bytes_omitted += out;
            b.tail.pop_front();
        }
    }

    bool OutputPipeline::prompt_noise(const std::string &raw) const
    {
        // Without the echo of control keys (ECHOCTL): ^C, ^D, ^\ ...
        std::string_view rest = raw;
        while (rest.size() >= 2 && rest[rest.size() - 2] == '^' &&
               (rest.back() == '?' || (rest.back() >= '@' && rest.back() <= '_')))
            rest.remove_suffix(2);
        const std::string t = trim(std::string(rest));
        return t.empty() || (!last_prompt_.empty() && t == trim(last_prompt_));
    }

    void OutputPipeline::release_held_prompt()
    {
        for (auto &l : held_prompt_)
            add_line(std::move(l));
        held_prompt_.clear();
    }

    void OutputPipeline::on_bytes(std::string_view raw, std::uint64_t now_ms)
    {
        stats_.bytes_in += raw.size();
        last_byte_ms_ = now_ms;
        if (now_ms >= echo_deadline_)
            cancel_input_echo();
        auto text = [&](std::string_view part)
        {
            if (part.empty())
                return;
            std::vector<std::string> lines;
            if (binary_run_ > 0)
            {
                lines.push_back("[binary output: " + human_bytes(binary_run_) + " not shown]");
                binary_run_ = 0;
            }
            san_.feed(part, lines);
            accept_lines(lines);
        };
        auto binary = [&](std::size_t n)
        {
            stats_.binary_bytes += n;
            binary_run_ += n;
        };
        if (!looks_binary(raw))
            return text(raw);
        // One read can hold the end of a text line, the binary, and the
        // text after it (the shell's prompt once `cat` is done): only the
        // lines from the first to the last binary-looking one are left out.
        std::size_t first = std::string_view::npos, last = 0;
        for (std::size_t at = 0; at < raw.size();)
        {
            const std::size_t nl = raw.find('\n', at);
            const std::size_t end = nl == std::string_view::npos ? raw.size() : nl + 1;
            const std::string_view piece = raw.substr(at, end - at);
            // Too short to judge by share: any NUL or broken UTF-8 is binary.
            if (piece.size() < 32 ? piece.find('\0') != std::string_view::npos || utf8_invalid_bytes(piece) > 0
                                  : looks_binary(piece))
            {
                if (first == std::string_view::npos)
                    first = at;
                last = end;
            }
            at = end;
        }
        if (first == std::string_view::npos)
            return binary(raw.size()); // binary as a whole, no line of it alone
        text(raw.substr(0, first));
        binary(last - first);
        text(raw.substr(last));
    }

    void OutputPipeline::set_screen_mode(bool on, bool keep_pending)
    {
        suppressed_ = on;
        if (on)
            cancel_input_echo();
        if (on && !keep_pending)
        {
            // An in-place redraw was taking shape as "lines": drop them, the
            // snapshot shows what they meant.
            batch_ = Batch{};
            held_prompt_.clear();
            (void)san_.take_partial();
        }
    }

    void OutputPipeline::new_prompt()
    {
        prompt_sent_ = 0;
        past_rate_ = false;
    }

    bool OutputPipeline::rate_ok(std::uint64_t now_ms)
    {
        while (!sent_times_.empty() && sent_times_.front() + 60000 <= now_ms)
            sent_times_.pop_front();
        return static_cast<int>(sent_times_.size()) < profile_.limits.messages_per_minute;
    }

    bool OutputPipeline::at_shell_prompt() const
    {
        // Only a prompt seen before counts: a progress line can end in "%"
        // too, but it does not start like the user's prompt. In another
        // folder the prompt changes in the middle ("user@host:/tmp$ " after
        // "user@host:~$ "): the same start and the same last mark are enough.
        const std::string &partial = san_.partial();
        if (partial.empty() || last_prompt_.empty() || san_.alt_screen() || suppressed_ || pending_echo_partial())
            return false;
        if (partial.ends_with(last_prompt_))
            return true;
        if (!matches_prompt(partial))
            return false;
        const std::string now = trim(partial), before = trim(last_prompt_);
        if (now.empty() || before.empty() || now.back() != before.back())
            return false;
        std::size_t same = 0;
        while (same < now.size() && same < before.size() && now[same] == before[same])
            ++same;
        return same >= std::min<std::size_t>(4, before.size());
    }

    std::vector<std::string> OutputPipeline::emit(std::uint64_t now_ms)
    {
        Batch b = std::move(batch_);
        batch_ = Batch{};
        std::vector<std::string> lines = std::move(b.head);
        if (b.omitted_lines > 0)
            lines.push_back("[\xE2\x80\xA6 " + group_thousands(b.omitted_lines) + " lines (" +
                            human_bytes(b.omitted_bytes) + ") omitted \xE2\x80\xA6]");
        for (auto &l : b.tail)
            lines.push_back(std::move(l));
        // Already neutralised (add_line): one message, never split.
        const std::vector<std::string> rows = squeeze_blank_lines(terminal_rows(std::move(lines), cols_));
        if (rows.empty())
            return {};
        std::string msg = agent_ + "\n```\n";
        for (std::size_t i = 0; i < rows.size(); ++i)
        {
            if (i > 0)
                msg += '\n';
            msg += rows[i];
        }
        msg += "\n```";
        stats_.bytes_sent += msg.size();
        ++stats_.messages;
        prompt_sent_ += msg.size();
        sent_times_.push_back(now_ms);
        return {std::move(msg)};
    }

    std::vector<std::string> OutputPipeline::poll(std::uint64_t now_ms, bool final, bool hold_partial)
    {
        if (final || now_ms >= echo_deadline_)
            cancel_input_echo();
        if (final)
        {
            std::string partial = san_.take_partial(prompt_suffix_size(san_.partial()));
            if (!partial.empty())
            {
                std::vector<std::string> l{partial};
                accept_lines(l);
            }
            if (binary_run_ > 0)
            {
                add_line("[binary output: " + human_bytes(binary_run_) + " not shown]");
                binary_run_ = 0;
            }
        }

        const bool idle = now_ms >= last_byte_ms_ + static_cast<std::uint64_t>(profile_.limits.idle_flush_ms);
        // The shell's prompt is back: the command's output is complete, no
        // need to wait for the quiet gap.
        const bool prompt_back = !final && !hold_partial && at_shell_prompt();

        // Unknown prompts (questions, password requests, etc.) remain visible.
        // Never filter complete output lines just because they look like a prompt.
        bool stopped_at_line = false; // the program went quiet on an unfinished line
        if ((idle || prompt_back) && !final && !hold_partial && !san_.partial().empty() && !san_.alt_screen() &&
            !suppressed_ && !pending_echo_partial())
        {
            const auto prompt_size = prompt_suffix_size(san_.partial());
            if (prompt_size)
                last_prompt_ = san_.partial().substr(san_.partial().size() - prompt_size);
            std::vector<std::string> l;
            if (std::string partial = san_.take_partial(prompt_size); !partial.empty())
                l.push_back(std::move(partial));
            if (prompt_size && (profile_.line_output.show_prompt || profile_.line_output.show_prompt_if_empty))
            {
                std::string prompt = san_.take_partial();
                if (profile_.line_output.show_prompt)
                    l.push_back(std::move(prompt));
                else if (awaiting_input_reply_ && !input_has_output_ &&
                         (l.empty() || trim(l.front()).empty()) && batch_.empty())
                    add_line(redact(prompt));
                awaiting_input_reply_ = false;
            }
            if (!l.empty())
            {
                const std::uint64_t before = lines_added_;
                accept_lines(l);
                // Not the output before the shell's prompt: a question.
                stopped_at_line = lines_added_ > before && !prompt_size;
            }
        }
        // Lines that only repeat the shell's prompt (a resize redraws it,
        // Enter or ^C on the computer prints it again) end the real output
        // they came with; on their own they are not worth a message.
        if (idle || final || prompt_back)
        {
            if (batch_.empty())
                held_prompt_.clear();
            else
                release_held_prompt();
        }
        if (batch_.empty())
            return {};

        // A program that keeps printing still gets a message now and then —
        // until this prompt's budget is spent; then it waits for a pause.
        const bool too_long =
            prompt_sent_ < profile_.limits.prompt_budget_bytes &&
            now_ms >= batch_.started_ms + static_cast<std::uint64_t>(profile_.limits.batch_max_ms);
        if (!(idle || final || prompt_back || too_long))
            return {};

        // Paced to the rate (a message that waits keeps collecting; nothing
        // is dropped but the middle of a long one). A program that went
        // quiet on an unfinished line may be asking something: that goes out
        // now, past the rate — once per prompt, so a progress line that keeps
        // pausing is paced as before.
        if (!final && !rate_ok(now_ms))
        {
            if (!stopped_at_line || past_rate_)
                return {};
            past_rate_ = true;
        }
        return emit(now_ms);
    }

    std::uint64_t OutputPipeline::next_deadline(bool hold_partial) const
    {
        const std::uint64_t idle_at = last_byte_ms_ + static_cast<std::uint64_t>(profile_.limits.idle_flush_ms);
        // Only a partial line poll() would take once output goes quiet. A
        // full-screen program's last row (snapshots show the screen) or one
        // held while someone types never is: its deadline would stay in the
        // past and wake the caller's loop at once, over and over.
        const bool partial = !hold_partial && !suppressed_ && !san_.alt_screen() && !san_.partial().empty() &&
                             (profile_.line_output.show_prompt || profile_.line_output.show_prompt_if_empty ||
                              prompt_suffix_size(san_.partial()) != san_.partial().size());
        if (!batch_.empty())
        {
            // Waiting for quiet, the prompt (poll() takes it as it comes),
            // the longest a message collects, or (rate-limited) the minute to
            // move on — or for the unfinished line, which may go out past
            // the rate (see poll()).
            std::uint64_t at = idle_at;
            if (prompt_sent_ < profile_.limits.prompt_budget_bytes)
                at = std::min(at, batch_.started_ms + static_cast<std::uint64_t>(profile_.limits.batch_max_ms));
            if (static_cast<int>(sent_times_.size()) >= profile_.limits.messages_per_minute && !sent_times_.empty())
            {
                at = std::max(at, sent_times_.front() + 60000);
                if (partial && !past_rate_)
                    at = std::min(at, pending_echo_partial() ? std::max(idle_at, echo_deadline_) : idle_at);
            }
            return at;
        }
        if (partial)
            return pending_echo_partial() ? echo_deadline_ : idle_at;
        return 0;
    }

    std::vector<std::string> OutputPipeline::tail(std::size_t n) const
    {
        std::vector<std::string> out;
        const std::size_t start = tail_.size() > n ? tail_.size() - n : 0;
        for (std::size_t i = start; i < tail_.size(); ++i)
            out.push_back(tail_[i]);
        if (!san_.partial().empty())
            out.push_back(redact(utf8_sanitize(san_.partial())));
        return out;
    }

    std::string OutputPipeline::last_line() const
    {
        if (!san_.partial().empty())
            return redact(utf8_sanitize(san_.partial()));
        return tail_.empty() ? std::string{} : tail_.back();
    }

    std::string OutputPipeline::shell_prompt() const
    {
        return redact(trim(utf8_sanitize(last_prompt_)));
    }

} // namespace yrun
