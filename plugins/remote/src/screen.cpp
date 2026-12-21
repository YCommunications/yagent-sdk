// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Terminal screen model — see screen.h.
#include "screen.h"

#include <algorithm>
#include <utility>

namespace yrun
{
    namespace
    {
        void append_utf8(std::string &out, char32_t cp)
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

        // The DEC special graphics set (ESC ( 0), as used by ncurses borders.
        char32_t dec_drawing(char32_t c)
        {
            switch (c)
            {
            case '`':
                return U'◆';
            case 'a':
                return U'▒';
            case 'f':
                return U'°';
            case 'g':
                return U'±';
            case 'j':
                return U'┘';
            case 'k':
                return U'┐';
            case 'l':
                return U'┌';
            case 'm':
                return U'└';
            case 'n':
                return U'┼';
            case 'o':
                return U'⎺';
            case 'p':
                return U'⎻';
            case 'q':
                return U'─';
            case 'r':
                return U'⎼';
            case 's':
                return U'⎽';
            case 't':
                return U'├';
            case 'u':
                return U'┤';
            case 'v':
                return U'┴';
            case 'w':
                return U'┬';
            case 'x':
                return U'│';
            case 'y':
                return U'≤';
            case 'z':
                return U'≥';
            case '{':
                return U'π';
            case '|':
                return U'≠';
            case '}':
                return U'£';
            case '~':
                return U'·';
            default:
                return c;
            }
        }

        // Decode one UTF-8 code point at s[i] (well-formed input: these are
        // our own rows). Advances i.
        char32_t next_cp(const std::string &s, std::size_t &i)
        {
            const auto c = static_cast<unsigned char>(s[i]);
            int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2
                               : (c & 0xF0) == 0xE0   ? 3
                                                      : 4;
            if (i + static_cast<std::size_t>(n) > s.size())
                n = 1;
            char32_t cp = n == 1 ? c : n == 2 ? (c & 0x1F)
                                   : n == 3   ? (c & 0x0F)
                                              : (c & 0x07);
            for (int k = 1; k < n; ++k)
                cp = (cp << 6) | (static_cast<unsigned char>(s[i + static_cast<std::size_t>(k)]) & 0x3F);
            i += static_cast<std::size_t>(n);
            return cp;
        }

        bool is_box_rule(char32_t cp)
        {
            // Box drawing (U+2500–U+257F) and the block edges terminals use for rules.
            return (cp >= 0x2500 && cp <= 0x257F) || cp == 0x2594 || cp == 0x2581;
        }

        bool is_side_border(char32_t cp)
        {
            return cp == 0x2502 || cp == 0x2503 || cp == 0x2551; // │ ┃ ║
        }

        std::string rtrim(std::string s)
        {
            while (!s.empty() && s.back() == ' ')
                s.pop_back();
            return s;
        }
    } // namespace

    int cell_width(char32_t cp)
    {
        if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0))
        {
            return 0;
        }
        if (cp < 0x0300)
        {
            return 1; // ASCII and Latin: the hot path
        }
        // Combining marks, zero-width spaces/joiners, variation selectors.
        if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x0483 && cp <= 0x0489) ||
            (cp >= 0x0591 && cp <= 0x05BD) || (cp >= 0x0610 && cp <= 0x061A) ||
            (cp >= 0x064B && cp <= 0x065F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
            (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x200B && cp <= 0x200F) ||
            (cp >= 0x2028 && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x2064) ||
            (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE00 && cp <= 0xFE0F) ||
            (cp >= 0xFE20 && cp <= 0xFE2F) || cp == 0xFEFF || (cp >= 0xE0100 && cp <= 0xE01EF))
        {
            return 0;
        }
        // East Asian wide / fullwidth and emoji presentation.
        if ((cp >= 0x1100 && cp <= 0x115F) || cp == 0x2329 || cp == 0x232A ||
            (cp >= 0x231A && cp <= 0x231B) || (cp >= 0x23E9 && cp <= 0x23EC) || cp == 0x23F0 ||
            cp == 0x23F3 || (cp >= 0x25FD && cp <= 0x25FE) || (cp >= 0x2614 && cp <= 0x2615) ||
            (cp >= 0x2648 && cp <= 0x2653) || cp == 0x267F || cp == 0x2693 || cp == 0x26A1 ||
            (cp >= 0x26AA && cp <= 0x26AB) || (cp >= 0x26BD && cp <= 0x26BE) ||
            (cp >= 0x26C4 && cp <= 0x26C5) || cp == 0x26CE || cp == 0x26D4 || cp == 0x26EA ||
            (cp >= 0x26F2 && cp <= 0x26F3) || cp == 0x26F5 || cp == 0x26FA || cp == 0x26FD ||
            cp == 0x2705 || (cp >= 0x270A && cp <= 0x270B) || cp == 0x2728 || cp == 0x274C ||
            cp == 0x274E || (cp >= 0x2753 && cp <= 0x2755) || cp == 0x2757 ||
            (cp >= 0x2795 && cp <= 0x2797) || cp == 0x27B0 || cp == 0x27BF ||
            (cp >= 0x2B1B && cp <= 0x2B1C) || cp == 0x2B50 || cp == 0x2B55 ||
            (cp >= 0x2E80 && cp <= 0x303E) || (cp >= 0x3041 && cp <= 0x33FF) ||
            (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
            (cp >= 0xA000 && cp <= 0xA4CF) || (cp >= 0xA960 && cp <= 0xA97F) ||
            (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
            (cp >= 0xFE10 && cp <= 0xFE19) || (cp >= 0xFE30 && cp <= 0xFE6F) ||
            (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) || cp == 0x1F004 ||
            cp == 0x1F0CF || cp == 0x1F18E || (cp >= 0x1F191 && cp <= 0x1F19A) ||
            (cp >= 0x1F200 && cp <= 0x1F2FF) || (cp >= 0x1F300 && cp <= 0x1F64F) ||
            (cp >= 0x1F680 && cp <= 0x1F6FF) || (cp >= 0x1F7E0 && cp <= 0x1F7EB) ||
            (cp >= 0x1F90C && cp <= 0x1F9FF) || (cp >= 0x1FA70 && cp <= 0x1FAFF) ||
            (cp >= 0x20000 && cp <= 0x3FFFD))
        {
            return 2;
        }
        return 1;
    }

    // -------------------------------------------------------------------------
    // Screen
    // -------------------------------------------------------------------------

    Screen::Screen(int cols, int rows) : cols_(std::max(cols, 2)), rows_(std::max(rows, 2))
    {
        reset();
    }

    Screen::Row Screen::blank_row() const
    {
        return Row(static_cast<std::size_t>(cols_), Cell{});
    }

    void Screen::reset()
    {
        main_grid_.assign(static_cast<std::size_t>(rows_), blank_row());
        alt_grid_.assign(static_cast<std::size_t>(rows_), blank_row());
        alt_ = false;
        cur_ = Cursor{};
        saved_ = Cursor{};
        saved_alt_ = Cursor{};
        wrap_pending_ = false;
        autowrap_ = true;
        insert_ = false;
        cursor_visible_ = true;
        bracketed_paste_ = false;
        app_cursor_keys_ = false;
        sync_update_ = false;
        top_ = 0;
        bottom_ = rows_ - 1;
        last_printed_ = 0;
        pen_bg_ = 0;
        pen_reverse_ = false;
        changed();
    }

    void Screen::resize(int cols, int rows)
    {
        cols = std::max(cols, 2);
        rows = std::max(rows, 2);
        if (cols == cols_ && rows == rows_)
            return;
        auto fit = [&](Grid &g, int keep_row) -> int
        {
            // Fewer rows: drop from the top so the cursor row stays visible,
            // as a terminal pushes them into its scrollback.
            int drop = 0;
            if (keep_row >= rows)
                drop = keep_row - rows + 1;
            g.erase(g.begin(), g.begin() + drop);
            g.resize(static_cast<std::size_t>(rows));
            for (auto &r : g)
            {
                r.resize(static_cast<std::size_t>(cols), Cell{});
                if (r.back().width == 2) // its tail fell off the edge
                    r.back() = Cell{};
                r.wrapped = false; // the old width's breaks mean nothing now
            }
            return drop;
        };
        const int drop = fit(grid(), cur_.row);
        fit(alt_ ? main_grid_ : alt_grid_, -1);
        cols_ = cols;
        rows_ = rows;
        cur_.row = std::clamp(cur_.row - drop, 0, rows_ - 1);
        cur_.col = std::clamp(cur_.col, 0, cols_ - 1);
        saved_.row = std::clamp(saved_.row, 0, rows_ - 1);
        saved_.col = std::clamp(saved_.col, 0, cols_ - 1);
        top_ = 0;
        bottom_ = rows_ - 1;
        wrap_pending_ = false;
        changed();
    }

    std::string Screen::take_responses()
    {
        return std::exchange(responses_, std::string{});
    }

    void Screen::feed(std::string_view bytes)
    {
        for (const char ch : bytes)
        {
            const auto c = static_cast<unsigned char>(ch);

            // UTF-8 is only meaningful for printable text.
            if (st_ == State::Ground && (utf8_need_ > 0 || c >= 0x80))
            {
                if (utf8_need_ > 0)
                {
                    if ((c & 0xC0) == 0x80)
                    {
                        utf8_cp_ = (utf8_cp_ << 6) | (c & 0x3F);
                        if (--utf8_need_ == 0)
                        {
                            const bool bad = utf8_cp_ > 0x10FFFF ||
                                             (utf8_cp_ >= 0xD800 && utf8_cp_ <= 0xDFFF);
                            put(bad ? U'�' : utf8_cp_);
                        }
                        continue;
                    }
                    utf8_need_ = 0;
                    put(U'�'); // truncated sequence; this byte starts afresh
                }
                if (c >= 0x80)
                {
                    if ((c & 0xE0) == 0xC0)
                    {
                        utf8_cp_ = c & 0x1F;
                        utf8_need_ = 1;
                    }
                    else if ((c & 0xF0) == 0xE0)
                    {
                        utf8_cp_ = c & 0x0F;
                        utf8_need_ = 2;
                    }
                    else if ((c & 0xF8) == 0xF0)
                    {
                        utf8_cp_ = c & 0x07;
                        utf8_need_ = 3;
                    }
                    else
                        put(U'�');
                    continue;
                }
            }

            switch (st_)
            {
            case State::Ground:
                if (c == 0x1B)
                    st_ = State::Esc;
                else if (c < 0x20 || c == 0x7F)
                    execute(c);
                else
                    put(c);
                break;

            case State::Esc:
                if (c == '[')
                {
                    params_.clear();
                    inter_.clear();
                    priv_ = 0;
                    st_ = State::Csi;
                }
                else if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_')
                    st_ = State::Str; // OSC / DCS / SOS / PM / APC: consumed, never kept
                else if (c >= 0x20 && c <= 0x2F)
                {
                    inter_.assign(1, static_cast<char>(c));
                    st_ = State::EscInter;
                }
                else if (c == 0x1B)
                    st_ = State::Esc;
                else if (c < 0x20)
                {
                    st_ = State::Ground;
                    execute(c);
                }
                else
                {
                    st_ = State::Ground;
                    esc_dispatch(c);
                }
                break;

            case State::EscInter:
                if (c >= 0x20 && c <= 0x2F)
                    break;
                st_ = State::Ground;
                if (!inter_.empty() && (inter_[0] == '(' || inter_[0] == ')'))
                {
                    (inter_[0] == '(' ? cur_.g0_drawing : cur_.g1_drawing) = (c == '0');
                }
                break;

            case State::Csi:
                if (c >= 0x30 && c <= 0x3F)
                {
                    if (c >= '<' && params_.empty() && priv_ == 0)
                        priv_ = static_cast<char>(c);
                    else if (params_.size() < 64)
                        params_.push_back(static_cast<char>(c));
                }
                else if (c >= 0x20 && c <= 0x2F)
                {
                    if (inter_.size() < 64) // bounded, as params_
                        inter_.push_back(static_cast<char>(c));
                }
                else if (c >= 0x40 && c <= 0x7E)
                {
                    st_ = State::Ground;
                    csi_dispatch(c);
                }
                else if (c == 0x1B)
                    st_ = State::Esc;
                else if (c == 0x18 || c == 0x1A)
                    st_ = State::Ground; // CAN, SUB: the sequence is cancelled
                else if (c < 0x20)
                    execute(c);
                else
                    st_ = State::Ground;
                break;

            case State::Str:
                if (c == 0x07 || c == 0x18 || c == 0x1A) // BEL ends it; CAN, SUB cancel it
                    st_ = State::Ground;
                else if (c == 0x1B)
                    st_ = State::StrEsc;
                break;

            case State::StrEsc:
                st_ = (c == '\\') ? State::Ground : State::Str;
                break;
            }
        }
    }

    void Screen::execute(unsigned char c)
    {
        switch (c)
        {
        case 0x08: // BS
            if (cur_.col > 0)
                --cur_.col;
            wrap_pending_ = false;
            break;
        case 0x09: // HT: tab stops every 8 columns
            cur_.col = std::min(cols_ - 1, (cur_.col / 8 + 1) * 8);
            wrap_pending_ = false;
            break;
        case 0x0A: // LF, VT, FF (the PTY's ONLCR already added the CR)
        case 0x0B:
        case 0x0C:
            index();
            wrap_pending_ = false;
            break;
        case 0x0D:
            cur_.col = 0;
            wrap_pending_ = false;
            break;
        case 0x0E:
            cur_.shift_out = true;
            break;
        case 0x0F:
            cur_.shift_out = false;
            break;
        default:
            break; // BEL, NUL, ...
        }
    }

    void Screen::fix_wide_at(int r, int c)
    {
        if (c < 0 || c >= cols_)
            return;
        Row &row = grid()[static_cast<std::size_t>(r)];
        auto &cell = row[static_cast<std::size_t>(c)];
        if (cell.width == 0 && c > 0)
        {
            row[static_cast<std::size_t>(c - 1)] = Cell{};
            cell = Cell{};
        }
        else if (cell.width == 2 && c + 1 < cols_)
        {
            row[static_cast<std::size_t>(c + 1)] = Cell{};
            cell = Cell{};
        }
    }

    void Screen::put(char32_t cp)
    {
        if (cp < 0x80 && (cur_.shift_out ? cur_.g1_drawing : cur_.g0_drawing))
            cp = dec_drawing(cp);
        const int w = cell_width(cp);
        if (w == 0)
            return; // text only: combining marks are dropped
        if (wrap_pending_)
        {
            wrap_pending_ = false;
            if (autowrap_)
            {
                grid()[static_cast<std::size_t>(cur_.row)].wrapped = true;
                cur_.col = 0;
                index();
            }
        }
        if (w == 2 && cur_.col == cols_ - 1)
        {
            if (autowrap_)
            {
                grid()[static_cast<std::size_t>(cur_.row)].wrapped = true;
                cur_.col = 0;
                index();
            }
            else
                cur_.col = cols_ - 2;
        }
        Row &row = grid()[static_cast<std::size_t>(cur_.row)];
        const auto col = static_cast<std::size_t>(cur_.col);
        if (insert_)
        {
            fix_wide_at(cur_.row, cur_.col);
            row.insert(row.begin() + static_cast<std::ptrdiff_t>(col), static_cast<std::size_t>(w), Cell{});
            row.resize(static_cast<std::size_t>(cols_));
            if (row.back().width == 2)
                row.back() = Cell{};
        }
        fix_wide_at(cur_.row, cur_.col);
        if (w == 2)
            fix_wide_at(cur_.row, cur_.col + 1);
        const std::uint32_t bg = pen_reverse_ ? kReverseBackground : pen_bg_;
        row[col] = Cell{cp, static_cast<std::uint8_t>(w), bg};
        if (w == 2)
            row[col + 1] = Cell{U' ', 0, bg};
        last_printed_ = cp;
        changed();
        if (cur_.col + w >= cols_)
        {
            cur_.col = cols_ - 1;
            wrap_pending_ = true;
        }
        else
            cur_.col += w;
    }

    void Screen::move_to(int row, int col, bool count_upward)
    {
        row = std::clamp(row, 0, rows_ - 1);
        col = std::clamp(col, 0, cols_ - 1);
        if (count_upward && row < cur_.row)
            ++upward_moves_;
        cur_.row = row;
        cur_.col = col;
        wrap_pending_ = false;
    }

    void Screen::index()
    {
        if (cur_.row == bottom_)
            scroll_up(top_, bottom_, 1);
        else if (cur_.row < rows_ - 1)
            ++cur_.row;
    }

    void Screen::reverse_index()
    {
        ++upward_moves_;
        if (cur_.row == top_)
            scroll_down(top_, bottom_, 1);
        else if (cur_.row > 0)
            --cur_.row;
    }

    void Screen::scroll_up(int top, int bottom, int n)
    {
        if (top > bottom)
            return;
        n = std::clamp(n, 1, bottom - top + 1);
        auto &g = grid();
        if (top == 0 && bottom == rows_ - 1 && n == 1)
        {
            // The common case (output scrolling up the whole screen): move
            // the top row to the bottom and blank it.
            Row r = std::move(g.front());
            g.pop_front();
            std::fill(r.begin(), r.end(), Cell{});
            r.wrapped = false;
            g.push_back(std::move(r));
            changed();
            return;
        }
        std::rotate(g.begin() + top, g.begin() + top + n, g.begin() + bottom + 1);
        for (int r = bottom - n + 1; r <= bottom; ++r) // rows are reused, never reallocated
        {
            std::fill(g[static_cast<std::size_t>(r)].begin(), g[static_cast<std::size_t>(r)].end(), Cell{});
            g[static_cast<std::size_t>(r)].wrapped = false;
        }
        changed();
    }

    void Screen::scroll_down(int top, int bottom, int n)
    {
        if (top > bottom)
            return;
        n = std::clamp(n, 1, bottom - top + 1);
        auto &g = grid();
        std::rotate(g.begin() + top, g.begin() + bottom + 1 - n, g.begin() + bottom + 1);
        for (int r = top; r < top + n; ++r)
        {
            std::fill(g[static_cast<std::size_t>(r)].begin(), g[static_cast<std::size_t>(r)].end(), Cell{});
            g[static_cast<std::size_t>(r)].wrapped = false;
        }
        changed();
    }

    void Screen::erase_cells(int r, int from, int to)
    {
        from = std::clamp(from, 0, cols_);
        to = std::clamp(to, 0, cols_);
        if (from >= to)
            return;
        Row &row = grid()[static_cast<std::size_t>(r)];
        if (from > 0 && row[static_cast<std::size_t>(from)].width == 0)
            row[static_cast<std::size_t>(from - 1)] = Cell{};
        if (to < cols_ && row[static_cast<std::size_t>(to)].width == 0)
            row[static_cast<std::size_t>(to)] = Cell{};
        for (int c = from; c < to; ++c)
            row[static_cast<std::size_t>(c)] = Cell{};
        if (to == cols_)
            row.wrapped = false; // no longer runs to the edge
        changed();
    }

    int Screen::param(std::size_t i, int fallback) const
    {
        if (i >= nums_.size() || nums_[i] <= 0)
            return fallback;
        return nums_[i];
    }

    void Screen::esc_dispatch(unsigned char c)
    {
        switch (c)
        {
        case '7': // DECSC
            saved_ = cur_;
            break;
        case '8': // DECRC
            cur_ = saved_;
            move_to(cur_.row, cur_.col, false);
            break;
        case 'D':
            index();
            wrap_pending_ = false;
            break;
        case 'E':
            cur_.col = 0;
            index();
            wrap_pending_ = false;
            break;
        case 'M':
            reverse_index();
            wrap_pending_ = false;
            break;
        case 'c':
            reset();
            break;
        default:
            break; // keypad modes, tab set, single shifts
        }
    }

    void Screen::set_private_mode(int mode, bool on)
    {
        switch (mode)
        {
        case 1: // DECCKM
            app_cursor_keys_ = on;
            break;
        case 6: // DECOM
            cur_.origin = on;
            move_to(on ? top_ : 0, 0, false);
            break;
        case 7:
            autowrap_ = on;
            if (!on)
                wrap_pending_ = false;
            break;
        case 25:
            cursor_visible_ = on;
            break;
        case 2004:
            bracketed_paste_ = on;
            break;
        case 2026:
            sync_update_ = on;
            break;
        case 1048:
            if (on)
                saved_ = cur_;
            else
            {
                cur_ = saved_;
                move_to(cur_.row, cur_.col, false);
            }
            break;
        case 47:
        case 1047:
        case 1049:
            if (on == alt_)
                break;
            if (on)
            {
                if (mode == 1049)
                    saved_alt_ = cur_;
                alt_ = true;
                alt_grid_.assign(static_cast<std::size_t>(rows_), blank_row());
            }
            else
            {
                alt_ = false;
                if (mode == 1049)
                {
                    cur_ = saved_alt_;
                    move_to(cur_.row, cur_.col, false);
                }
            }
            top_ = 0;
            bottom_ = rows_ - 1;
            wrap_pending_ = false;
            changed();
            break;
        default:
            break; // mouse, focus ...
        }
    }

    void Screen::csi_dispatch(unsigned char final_byte)
    {
        nums_.clear();
        {
            int cur = -1;
            for (const char ch : params_)
            {
                if (ch >= '0' && ch <= '9')
                    cur = std::min(99999, (cur < 0 ? 0 : cur) * 10 + (ch - '0'));
                else if (ch == ';' || ch == ':')
                {
                    nums_.push_back(cur);
                    cur = -1;
                }
            }
            nums_.push_back(cur);
        }
        if (!inter_.empty())
            return; // DECSCUSR, soft reset, ...: nothing for a text grid

        const int n = param(0, 1);
        const int region_top = cur_.row >= top_ ? top_ : 0;
        const int region_bottom = cur_.row <= bottom_ ? bottom_ : rows_ - 1;

        if (priv_ == '?')
        {
            if (final_byte == 'h' || final_byte == 'l')
            {
                for (const int m : nums_)
                    set_private_mode(m, final_byte == 'h');
            }
            return;
        }
        if (priv_ == '>')
        {
            if (final_byte == 'c' && answer_queries_)
                responses_ += "\x1b[>0;0;0c";
            return; // kitty keyboard, modifyOtherKeys, XTVERSION ...
        }
        if (priv_ != 0)
            return;

        switch (final_byte)
        {
        case 'A': // CUU
            move_to(std::max(cur_.row - n, region_top), cur_.col);
            break;
        case 'B': // CUD
        case 'e': // VPR
            move_to(std::min(cur_.row + n, region_bottom), cur_.col);
            break;
        case 'C': // CUF
        case 'a': // HPR
            move_to(cur_.row, cur_.col + n);
            break;
        case 'D': // CUB
            move_to(cur_.row, cur_.col - n);
            break;
        case 'E': // CNL
            move_to(std::min(cur_.row + n, region_bottom), 0);
            break;
        case 'F': // CPL
            move_to(std::max(cur_.row - n, region_top), 0);
            break;
        case 'G': // CHA
        case '`': // HPA
            move_to(cur_.row, n - 1);
            break;
        case 'H': // CUP
        case 'f': // HVP
        {
            int row = param(0, 1) - 1;
            if (cur_.origin)
                row = std::min(row + top_, bottom_);
            move_to(row, param(1, 1) - 1);
            break;
        }
        case 'd': // VPA
        {
            int row = n - 1;
            if (cur_.origin)
                row = std::min(row + top_, bottom_);
            move_to(row, cur_.col);
            break;
        }
        case 'I': // CHT
            for (int i = 0; i < n; ++i)
                execute(0x09);
            break;
        case 'Z': // CBT
            move_to(cur_.row, std::max(0, ((cur_.col - 1) / 8 - (n - 1)) * 8));
            break;
        case 'J': // ED
        {
            const int mode = param(0, 0);
            if (mode == 0)
            {
                erase_cells(cur_.row, cur_.col, cols_);
                for (int r = cur_.row + 1; r < rows_; ++r)
                    erase_cells(r, 0, cols_);
            }
            else if (mode == 1)
            {
                for (int r = 0; r < cur_.row; ++r)
                    erase_cells(r, 0, cols_);
                erase_cells(cur_.row, 0, cur_.col + 1);
            }
            else if (mode == 2)
            {
                for (int r = 0; r < rows_; ++r)
                    erase_cells(r, 0, cols_);
            }
            wrap_pending_ = false;
            break; // 3 = scrollback only: nothing on screen changes
        }
        case 'K': // EL
        {
            const int mode = param(0, 0);
            if (mode == 0)
                erase_cells(cur_.row, cur_.col, cols_);
            else if (mode == 1)
                erase_cells(cur_.row, 0, cur_.col + 1);
            else if (mode == 2)
                erase_cells(cur_.row, 0, cols_);
            wrap_pending_ = false;
            break;
        }
        case 'X': // ECH
            erase_cells(cur_.row, cur_.col, cur_.col + n);
            wrap_pending_ = false;
            break;
        case '@': // ICH
        {
            fix_wide_at(cur_.row, cur_.col);
            Row &row = grid()[static_cast<std::size_t>(cur_.row)];
            const int k = std::min(n, cols_ - cur_.col);
            row.insert(row.begin() + cur_.col, static_cast<std::size_t>(k), Cell{});
            row.resize(static_cast<std::size_t>(cols_));
            if (row.back().width == 2)
                row.back() = Cell{};
            wrap_pending_ = false;
            changed();
            break;
        }
        case 'P': // DCH
        {
            fix_wide_at(cur_.row, cur_.col);
            Row &row = grid()[static_cast<std::size_t>(cur_.row)];
            const int k = std::min(n, cols_ - cur_.col);
            fix_wide_at(cur_.row, cur_.col + k);
            row.erase(row.begin() + cur_.col, row.begin() + cur_.col + k);
            row.resize(static_cast<std::size_t>(cols_), Cell{});
            wrap_pending_ = false;
            changed();
            break;
        }
        case 'L': // IL
            if (cur_.row >= top_ && cur_.row <= bottom_)
            {
                scroll_down(cur_.row, bottom_, n);
                move_to(cur_.row, 0, false);
            }
            break;
        case 'M': // DL
            if (cur_.row >= top_ && cur_.row <= bottom_)
            {
                scroll_up(cur_.row, bottom_, n);
                move_to(cur_.row, 0, false);
            }
            break;
        case 'S': // SU
            scroll_up(top_, bottom_, n);
            break;
        case 'T': // SD (five parameters would be mouse tracking)
            if (nums_.size() <= 1)
            {
                ++upward_moves_;
                scroll_down(top_, bottom_, n);
            }
            break;
        case 'b': // REP
            if (last_printed_ != 0)
            {
                const int k = std::min(n, cols_ * rows_);
                for (int i = 0; i < k; ++i)
                    put(last_printed_);
            }
            break;
        case 'r': // DECSTBM
        {
            const int t = param(0, 1) - 1;
            const int b = param(1, rows_) - 1;
            if (t < b && b < rows_)
            {
                top_ = t;
                bottom_ = b;
                move_to(cur_.origin ? top_ : 0, 0, false);
            }
            break;
        }
        case 's': // SCOSC (without parameters; with them it is DECSLRM)
            if (params_.empty())
                saved_ = cur_;
            break;
        case 'u': // SCORC
            if (params_.empty())
            {
                cur_ = saved_;
                move_to(cur_.row, cur_.col, false);
            }
            break;
        case 'h':
        case 'l':
            for (const int m : nums_)
            {
                if (m == 4)
                    insert_ = (final_byte == 'h');
            }
            break;
        case 'n': // DSR
            if (!answer_queries_)
                break;
            if (param(0, 0) == 5)
                responses_ += "\x1b[0n";
            else if (param(0, 0) == 6)
            {
                const int row = cur_.row - (cur_.origin ? top_ : 0) + 1;
                responses_ += "\x1b[" + std::to_string(row) + ";" + std::to_string(cur_.col + 1) + "R";
            }
            break;
        case 'c': // DA1
            if (answer_queries_ && param(0, 0) == 0)
                responses_ += "\x1b[?1;2c";
            break;
        case 'm':
            select_graphic_rendition();
            break;
        default:
            break; // the rest: no effect on the text
        }
    }

    // SGR: only the background is kept (and reverse video, which makes the
    // foreground the background) — what tells a dialog's selected button
    // apart. Extended colours are skipped whole, so that "38;2;48;…" does not
    // read as a background.
    void Screen::select_graphic_rendition()
    {
        if (nums_.empty())
            nums_.push_back(0);
        for (std::size_t i = 0; i < nums_.size(); ++i)
        {
            const int p = nums_[i] < 0 ? 0 : nums_[i];
            auto at = [&](std::size_t k)
            { return k < nums_.size() && nums_[k] > 0 ? nums_[k] : 0; };
            if (p == 0)
            {
                pen_bg_ = 0;
                pen_reverse_ = false;
            }
            else if (p == 7)
                pen_reverse_ = true;
            else if (p == 27)
                pen_reverse_ = false;
            else if (p >= 40 && p <= 47)
                pen_bg_ = 0x01000000u | static_cast<std::uint32_t>(p - 40);
            else if (p >= 100 && p <= 107)
                pen_bg_ = 0x01000000u | static_cast<std::uint32_t>(p - 100 + 8);
            else if (p == 49)
                pen_bg_ = 0;
            else if (p == 38 || p == 48 || p == 58)
            {
                std::uint32_t colour = 0;
                if (at(i + 1) == 5)
                {
                    colour = 0x01000000u | static_cast<std::uint32_t>(at(i + 2) & 0xFF);
                    i += 2;
                }
                else if (at(i + 1) == 2)
                {
                    colour = 0x02000000u | static_cast<std::uint32_t>((at(i + 2) & 0xFF) << 16) |
                             static_cast<std::uint32_t>((at(i + 3) & 0xFF) << 8) |
                             static_cast<std::uint32_t>(at(i + 4) & 0xFF);
                    i += 4;
                }
                if (p == 48)
                    pen_bg_ = colour;
            }
        }
    }

    std::string Screen::row_text(int r) const
    {
        std::string out;
        if (r < 0 || r >= rows_)
            return out;
        for (const Cell &c : grid()[static_cast<std::size_t>(r)])
        {
            if (c.width == 0)
                continue;
            append_utf8(out, c.ch);
        }
        return rtrim(std::move(out));
    }

    std::vector<std::string> Screen::text_rows() const
    {
        std::vector<std::string> out;
        out.reserve(static_cast<std::size_t>(rows_));
        for (int r = 0; r < rows_; ++r)
            out.push_back(row_text(r));
        return out;
    }

    std::vector<std::vector<std::uint32_t>> Screen::background_rows() const
    {
        std::vector<std::vector<std::uint32_t>> out;
        out.reserve(static_cast<std::size_t>(rows_));
        for (const Row &row : grid())
        {
            auto &bgs = out.emplace_back();
            bgs.reserve(row.size());
            for (const Cell &c : row)
            {
                if (c.width != 0)
                    bgs.push_back(c.bg);
            }
        }
        return out;
    }

    std::vector<bool> Screen::wrapped_rows() const
    {
        // A flag left behind when a program rewrote the row shorter does not
        // count: the last cell must still hold text (or a wide character's tail).
        std::vector<bool> out;
        out.reserve(static_cast<std::size_t>(rows_));
        for (const Row &row : grid())
            out.push_back(row.wrapped && !row.empty() &&
                          (row.back().ch != U' ' || row.back().width == 0));
        return out;
    }

    // -------------------------------------------------------------------------
    // Phone rendering
    // -------------------------------------------------------------------------

    std::string phone_row(const std::string &raw)
    {
        static const std::string kShortRule = "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80"
                                              "\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80"; // 8 × ─
        std::string row = rtrim(raw);

        // Decode once: classify the row and find its borders.
        std::vector<std::pair<char32_t, std::size_t>> cps; // (code point, byte offset)
        for (std::size_t i = 0; i < row.size();)
        {
            const std::size_t at = i;
            cps.emplace_back(next_cp(row, i), at);
        }
        std::size_t visible = 0, rule = 0;
        for (const auto &[cp, _] : cps)
        {
            if (cp == U' ')
                continue;
            ++visible;
            if (is_box_rule(cp) || cp == U'-' || cp == U'=' || cp == U'_')
                ++rule;
        }
        if (visible >= 10 && rule == visible)
            return kShortRule; // a terminal-wide rule or box edge

        // "│ text │" → "text" (also "│ text" with the right edge cut off).
        std::size_t first = 0;
        while (first < cps.size() && cps[first].first == U' ')
            ++first;
        if (first < cps.size() && is_side_border(cps[first].first))
        {
            const std::size_t start = first + 1 < cps.size() ? cps[first + 1].second : row.size();
            std::size_t end = row.size();
            if (cps.size() > first + 1 && is_side_border(cps.back().first))
                end = cps.back().second;
            std::string inner = rtrim(row.substr(start, end - start));
            if (!inner.empty() && inner[0] == ' ')
                inner.erase(0, 1);
            row = inner;
        }

        // Long runs of box-drawing characters inside a row are shortened.
        std::string compact;
        int run = 0;
        char32_t run_cp = 0;
        for (std::size_t i = 0; i < row.size();)
        {
            const std::size_t at = i;
            const char32_t cp = next_cp(row, i);
            if (is_box_rule(cp) && cp == run_cp)
                ++run;
            else
            {
                run_cp = is_box_rule(cp) ? cp : 0;
                run = 1;
            }
            if (run <= 8)
                compact.append(row, at, i - at);
        }
        return rtrim(std::move(compact));
    }

    bool is_rule_row(const std::string &row)
    {
        std::size_t visible = 0;
        for (std::size_t i = 0; i < row.size();)
        {
            const char32_t cp = next_cp(row, i);
            if (cp == U' ')
                continue;
            if (!is_box_rule(cp) && cp != U'-' && cp != U'=' && cp != U'_')
                return false;
            ++visible;
        }
        return visible >= 3;
    }

    std::vector<std::u32string> cell_rows(const std::vector<std::string> &rows)
    {
        std::vector<std::u32string> out;
        out.reserve(rows.size());
        for (const auto &r : rows)
        {
            auto &cells = out.emplace_back();
            for (const char32_t cp : to_utf32(r))
            {
                cells.push_back(cp);
                if (cell_width(cp) == 2)
                    cells.push_back(0);
            }
        }
        return out;
    }

    int side_panel_column(const std::vector<std::u32string> &cells)
    {
        std::size_t width = 0;
        for (const auto &c : cells)
            width = std::max(width, c.size());
        const std::size_t need = std::max<std::size_t>(2, cells.size() / 3);
        for (std::size_t col = width / 2; col + 4 < width; ++col)
        {
            std::size_t right = 0;
            bool gutter = true;
            for (const auto &c : cells)
            {
                auto blank = [&](std::size_t k)
                { return k >= c.size() || c[k] == U' '; };
                gutter = gutter && blank(col - 1) && blank(col - 2);
                bool text = false;
                for (std::size_t k = col; k < c.size() && !text; ++k)
                    text = c[k] != U' ';
                right += text ? 1 : 0;
            }
            if (gutter && right >= need)
                return static_cast<int>(col);
        }
        return -1;
    }

    int display_width(const std::string &utf8)
    {
        int w = 0;
        for (std::size_t i = 0; i < utf8.size();)
            w += cell_width(next_cp(utf8, i));
        return w;
    }

    std::u32string to_utf32(const std::string &utf8)
    {
        std::u32string out;
        out.reserve(utf8.size());
        for (std::size_t i = 0; i < utf8.size();)
            out.push_back(next_cp(utf8, i));
        return out;
    }

    std::string to_utf8(std::u32string_view cps)
    {
        std::string out;
        out.reserve(cps.size());
        for (const char32_t cp : cps)
            append_utf8(out, cp);
        return out;
    }

    std::vector<std::string> phone_rows(const std::vector<std::string> &rows)
    {
        std::vector<std::string> mapped;
        mapped.reserve(rows.size());
        for (const auto &raw : rows)
            mapped.push_back(phone_row(raw));
        return tidy_rows(std::move(mapped));
    }

    std::vector<std::string> tidy_rows(std::vector<std::string> rows)
    {
        // Blank rows: none at the ends, at most one in a row inside.
        std::vector<std::string> tidy;
        for (auto &r : rows)
        {
            if (r.empty() && (tidy.empty() || tidy.back().empty()))
                continue;
            tidy.push_back(std::move(r));
        }
        while (!tidy.empty() && tidy.back().empty())
            tidy.pop_back();
        return tidy;
    }

} // namespace yrun
