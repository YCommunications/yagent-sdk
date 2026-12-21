// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// The terminal screen model for y-run. A small VT100/xterm emulator that keeps the text grid a
// real terminal would show — enough for snapshots of full-screen programs
// (top, less, vim), of programs that redraw in place (Claude Code, progress
// displays), for `/screen`, and for the profile's prompt detection.
//
// Text only: colours and attributes are dropped — except each cell's
// background (an SGR background colour, or reverse video), which is how TUIs
// mark the selected button of a dialog —, combining marks are dropped,
// title / clipboard / hyperlink strings are consumed and never kept. It is
// written here rather than vendored (libvterm) so y-run keeps building with a
// C++20 compiler and pthreads alone.
//
// Handled: printable UTF-8 with East Asian wide characters, deferred
// autowrap, CR/LF/BS/HT, cursor motion (CUU/CUD/CUF/CUB/CNL/CPL/CHA/HPA/
// VPA/CUP/HVP and their relative forms), ED/EL/ECH, ICH/DCH/IL/DL, SU/SD,
// IND/NEL/RI, scroll regions (DECSTBM), origin mode, insert mode, save/
// restore cursor (DECSC/DECRC, CSI s/u), the alternate screen (47/1047/1049),
// REP, the DEC line-drawing charset, RIS, and the queries a program may wait
// on (DSR 5/6, DA1/DA2) when y-run is the only terminal (headless).
#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace yrun
{
    class Screen
    {
    public:
        Screen(int cols = 80, int rows = 24);

        void resize(int cols, int rows);
        void feed(std::string_view bytes);

        int cols() const { return cols_; }
        int rows() const { return rows_; }
        int cursor_row() const { return cur_.row; }
        int cursor_col() const { return cur_.col; }
        bool cursor_visible() const { return cursor_visible_; }
        // The cursor's row while the program shows it, else -1. A full-screen
        // program that hides it (OpenCode's and crush's question forms) leaves
        // it wherever its last redraw stopped: it marks neither the highlighted
        // option nor a field being typed in. Prompt detection reads this.
        int shown_cursor_row() const { return cursor_visible_ ? cur_.row : -1; }
        bool alt_screen() const { return alt_; }
        // The program asked for pasted text to be framed (CSI ?2004h).
        bool bracketed_paste() const { return bracketed_paste_; }
        // The program asked for application cursor keys (DECCKM, CSI ?1h):
        // an arrow is then ESC O A, not ESC [ A. Full-screen programs (less,
        // htop, vim) turn it on and read only that form.
        bool app_cursor_keys() const { return app_cursor_keys_; }
        // Inside a synchronized update (CSI ?2026h … ?2026l): the program is
        // drawing a frame, and the screen is half old, half new.
        bool synchronized_update() const { return sync_update_; }

        // Row text, UTF-8, trailing blanks trimmed.
        std::string row_text(int row) const;
        std::vector<std::string> text_rows() const;
        // Per row: the terminal wrapped its text onto the next row and it
        // still runs to the right edge — one line, broken only by the width.
        std::vector<bool> wrapped_rows() const;
        // Per row, per character of row_text (untrimmed): its background —
        // 0 for the terminal's default, else an opaque value that is equal
        // for equal backgrounds (kReverseBackground for reverse video).
        std::vector<std::vector<std::uint32_t>> background_rows() const;
        static constexpr std::uint32_t kReverseBackground = 0x03000000;

        // Bumps on every change to what is shown (not on cursor motion).
        std::uint64_t generation() const { return generation_; }
        // How often the program moved the cursor UP to rewrite earlier rows
        // (CUU, CPL, VPA, CUP, RI ...) — the mark of an in-place redraw.
        // Cursor restores do not count.
        std::uint64_t upward_moves() const { return upward_moves_; }

        // Answer terminal queries (DSR, DA) — only when y-run is the only
        // terminal; with a local terminal attached, that terminal answers.
        void set_answer_queries(bool on) { answer_queries_ = on; }
        std::string take_responses();

    private:
        struct Cell
        {
            char32_t ch = U' ';
            std::uint8_t width = 1; // 2 = wide (next cell is its tail), 0 = tail
            std::uint32_t bg = 0;   // see background_rows()
        };
        struct Row : std::vector<Cell>
        {
            using std::vector<Cell>::vector;
            bool wrapped = false; // autowrap continued this row on the next
        };

        struct Cursor
        {
            int row = 0;
            int col = 0;
            bool origin = false;     // DECOM
            bool g0_drawing = false; // ESC ( 0
            bool g1_drawing = false; // ESC ) 0
            bool shift_out = false;  // SO selects G1
        };

        enum class State
        {
            Ground,
            Esc,
            EscInter, // ESC followed by an intermediate (charset designation, #)
            Csi,
            Str,    // OSC / DCS / SOS / PM / APC body
            StrEsc, // ESC inside a string (maybe ST)
        };

        void put(char32_t cp);
        void execute(unsigned char c);
        void esc_dispatch(unsigned char final_byte);
        void csi_dispatch(unsigned char final_byte);
        void select_graphic_rendition();
        void set_private_mode(int mode, bool on);

        int param(std::size_t i, int fallback) const;
        Row blank_row() const;
        using Grid = std::deque<Row>; // a full-screen scroll is one pop + one push
        Grid &grid() { return alt_ ? alt_grid_ : main_grid_; }
        const Grid &grid() const { return alt_ ? alt_grid_ : main_grid_; }

        void move_to(int row, int col, bool count_upward = true);
        void index();         // LF / IND: down, scroll at the bottom margin
        void reverse_index(); // RI: up, scroll down at the top margin
        void scroll_up(int top, int bottom, int n);
        void scroll_down(int top, int bottom, int n);
        void erase_cells(int row, int from, int to); // [from, to)
        void fix_wide_at(int row, int col);          // break a wide pair cut by an edit
        void changed() { ++generation_; }
        void reset();

        int cols_;
        int rows_;
        Grid main_grid_;
        Grid alt_grid_;
        bool alt_ = false;
        Cursor cur_;
        Cursor saved_;     // DECSC / CSI s
        Cursor saved_alt_; // 1049 enter
        bool wrap_pending_ = false;
        bool autowrap_ = true;
        bool insert_ = false;
        bool cursor_visible_ = true;
        bool bracketed_paste_ = false;
        bool app_cursor_keys_ = false;
        bool sync_update_ = false;
        int top_ = 0;    // scroll region, inclusive
        int bottom_ = 0; // inclusive
        char32_t last_printed_ = 0;
        // The SGR state that matters here: the background new text gets.
        std::uint32_t pen_bg_ = 0;
        bool pen_reverse_ = false;

        State st_ = State::Ground;
        std::string params_;
        std::string inter_;
        char priv_ = 0;
        std::vector<int> nums_;
        // UTF-8 decoding across feed() calls.
        char32_t utf8_cp_ = 0;
        int utf8_need_ = 0;

        bool answer_queries_ = false;
        std::string responses_;
        std::uint64_t generation_ = 0;
        std::uint64_t upward_moves_ = 0;
    };

    // Display width of a code point: 0 (combining / zero-width), 1, or 2
    // (East Asian wide and emoji). Close to wcwidth; terminals differ at the
    // edges, which only shifts columns in a snapshot.
    int cell_width(char32_t cp);

    // The screen as a phone shows it: trailing blanks trimmed, blank rows at
    // the top and bottom dropped and inner runs collapsed to one, box side
    // borders ("│ text │") stripped and long horizontal rules shortened — a
    // terminal-wide rule wraps into a wall of dashes on a phone. For screen
    // rows in chat text (notices, answers); a screen snapshot keeps the rows
    // as drawn, since the apps show it as a grid that never rewraps.
    std::vector<std::string> phone_rows(const std::vector<std::string> &rows);
    // Only the blank-row tidying of phone_rows (rows already phone_row()ed,
    // or a snapshot's rows as drawn).
    std::vector<std::string> tidy_rows(std::vector<std::string> rows);
    // One row of that, without the blank-row tidying (keeps row positions).
    std::string phone_row(const std::string &row);
    // A phone_row() that is only a rule or box edge (an input box's border).
    bool is_rule_row(const std::string &row);
    // The rows' cells, one code point per column (a wide character's second
    // column is 0).
    std::vector<std::u32string> cell_rows(const std::vector<std::string> &rows);
    // Where a panel beside the text starts (a sidebar): the leftmost column
    // in the right half with two blank columns before it on every row and
    // text from it on at least a third of the rows; -1 if none.
    int side_panel_column(const std::vector<std::u32string> &cells);
    // Display width of UTF-8 text: the sum of cell_width.
    int display_width(const std::string &utf8);
    // UTF-8 ⇄ code points (well-formed input: rows of this screen model).
    std::u32string to_utf32(const std::string &utf8);
    std::string to_utf8(std::u32string_view cps);

} // namespace yrun
