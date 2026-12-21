// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Line-mode output for y-run (// "Output limits"). Any child can print without bound; the daemon only caps a
// message at 10 MiB, so the useful limits live here:
//
//   * TermSanitizer turns raw PTY bytes into plain lines: escape sequences
//     are consumed (title, clipboard and hyperlink controls never leave the
//     machine), carriage-return spinners collapse to their last state, the
//     alternate screen is detected, and mostly-binary chunks are reported by
//     size instead of forwarded.
//   * OutputPipeline collects lines into ONE message at a time and sends it
//     when the output ends: the program went quiet for limits.idle_flush_ms
//     (the quiet gap: a pause shorter than that is part of the same output),
//     the shell's prompt came back, or it has been printing for
//     limits.batch_max_ms without a pause (so a long run is not held back).
//     A message is never split into parts: past limits.message_lines lines
//     or limits.message_bytes its middle is left out, as one "… N lines
//     omitted …" line between its first and its last lines. Only those are
//     kept while it collects, so memory is bounded whatever the program
//     prints. Messages are paced to limits.messages_per_minute (a message
//     waiting for the rate keeps collecting) — but an unfinished line the
//     program went quiet on, likely a question, goes out at once past the
//     rate, once per prompt. Past a per-prompt budget of bytes sent, a
//     program that keeps printing gets no more messages until it pauses;
//     each new prompt starts a fresh budget. The PTY is always drained;
//     asks never pass through here.
#pragma once

#include "profile.h"

#include <cstdint>
#include <deque>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace yrun
{
    class TermSanitizer
    {
    public:
        // Feed raw bytes; completed lines (without "\n") are appended to `out`.
        void feed(std::string_view bytes, std::vector<std::string> &out);
        // The current unterminated line — typically a prompt.
        const std::string &partial() const { return line_; }
        // Keep a recognised prompt suffix in the terminal model when only
        // the output before it is consumed (e.g. `printf text` with no LF).
        std::string take_partial(std::size_t keep_suffix = 0);
        bool alt_screen() const { return alt_; }
        // The terminal width (0 = unknown). With it a CR returns to the start
        // of the current terminal row, as on screen, not of the whole line: a
        // line editor wraps a long echo with " \r" at the right margin.
        void set_cols(int cols) { cols_ = cols; }
        // A terminal that RENDERS the program's output instead of passing its
        // bytes through (Windows' pseudo console): it writes a screen, and
        // stands absolute cursor moves (CUP, VPA) for the line feeds and
        // blank lines the program printed, and CUF for runs of spaces. With
        // this on, the cursor's row is tracked (`rows` = the screen height)
        // and those moves are read back as the text they replace. Off (the
        // POSIX pseudo-terminal), they are layout, as before.
        void set_rendered(bool on, int rows)
        {
            rendered_ = on;
            rows_ = rows;
        }

        // Lines longer than this are emitted in pieces so memory stays bounded
        // even for a multi-GB line with no newline.
        static constexpr std::size_t kMaxLineBytes = 16 * 1024;

    private:
        enum class State
        {
            Ground,
            Esc,
            Csi,
            Str,    // OSC / DCS / SOS / PM / APC body
            StrEsc, // saw ESC inside a string (maybe ST)
            Charset // ESC ( X and friends: one more byte
        };
        void finish_line(std::vector<std::string> &out);
        void emit_line(std::vector<std::string> &out, std::string line);
        void csi_final(char final_byte, std::vector<std::string> &out);
        void move_up(std::size_t n);
        void line_feed();
        void advance_column(unsigned char c);

        State st_ = State::Ground;
        std::string csi_;
        std::string line_;
        bool cr_pending_ = false;
        bool alt_ = false;
        std::size_t held_blank_ = 0; // blank lines waiting for the next text
        // The last lines mirrored, and how many of them the cursor is above
        // (moved up into for a redraw).
        static constexpr std::size_t kRecentLines = 64;
        std::deque<std::string> recent_;
        std::size_t up_ = 0;
        // Cursor column, and where in line_ the cursor's terminal row starts.
        int cols_ = 0;
        int col_ = 0;
        std::size_t row_start_ = 0;
        char32_t cp_ = 0; // UTF-8 character being decoded
        int cp_len_ = 0;
        int cp_left_ = 0;
        // set_rendered: the cursor's screen row (1-based) and the height.
        bool rendered_ = false;
        int rows_ = 0;
        int row_ = 1;
    };

    // Neutralise text that would otherwise be interpreted by the apps or
    // break the code fence it is shown in: "[[" (inline-button syntax), a
    // leading "> PRIORITY", and "```" (unless `fences`: markdown shown as
    // markdown keeps its code blocks).
    std::string neutralize(std::string_view text, bool fences = false);

    // A program's own final answer (markdown, from its hook) as phone
    // messages: kept as written — code blocks included — with only the
    // inline-button syntax and a priority banner neutralised. Longer than
    // `cap`, it is split at line boundaries into parts headed "<agent> ·
    // i/n", a code block closed at the end of a part and reopened in the
    // next; past `max_parts` the rest is cut with a marker.
    std::vector<std::string> format_answer(const std::string &text, const std::string &agent,
                                           std::size_t cap, std::size_t max_parts);

    // Split `lines` into phone messages of at most `cap` bytes each. Every part
    // stands alone: a header naming the agent (and "i/n" when split) and its
    // own code fence. Deterministic; nothing is summarised.
    std::vector<std::string> format_output(const std::vector<std::string> &lines,
                                           const std::string &agent,
                                           std::size_t cap);

    // One screen snapshot as a single phone message: a header line, then the
    // rows in a code fence. Rows are dropped from the TOP until it fits `cap`
    // (the bottom is where a program waits for input); never split.
    std::string format_snapshot(const std::vector<std::string> &rows, const std::string &header,
                                std::size_t cap);

    // The part of a settled screen that answers the last input, for a phone
    // with the live screen hidden. `rows` are Screen::text_rows. With
    // `input_row` (the profile's result.input_row): the rows between the last
    // prompt echo and the input box; `cut` is set when no echo is left on the
    // screen (the start of the answer scrolled away). The echo is the input
    // row above the box, or a row matching `echo_row` (result.echo_row) when
    // the program shows sent prompts differently. With echo_row, a closing
    // input_row must follow the latest echo; otherwise there is no result.
    // Without input_row: the
    // whole screen. Rows are tidied as phone_rows does.
    // With `side_panel` (result.side_panel) a panel beside the answer (a
    // sidebar, after a blank gutter on every row) is left out.
    std::vector<std::string> result_rows(const std::vector<std::string> &rows,
                                         const std::regex *input_row, bool *cut,
                                         const std::regex *echo_row = nullptr, bool side_panel = false);

    // Those rows as one chat message that reads as an answer, not a screen:
    // lines the program wrapped (at about `cols`, the terminal width) are
    // joined back into paragraphs — lists, tables, code and short lines are
    // left alone —, text that markdown would turn into a heading or a rule
    // is defused, and past `cap` the top is cut: the end of an answer is
    // what matters. "" when there is nothing.
    std::string format_result(const std::vector<std::string> &rows, bool cut, std::size_t cap,
                              int cols);

    // "2.3 MB", "18 412".
    std::string human_bytes(std::uint64_t n);
    std::string group_thousands(std::uint64_t n);

    class OutputPipeline
    {
    public:
        OutputPipeline(const Profile &profile, std::string agent);

        // A new prompt (text or an answer from the phone, /stop, Enter on the
        // computer): its output gets a fresh budget.
        void new_prompt();

        // Raw bytes from the PTY. Always accepted (the PTY is always drained).
        void on_bytes(std::string_view raw, std::uint64_t now_ms);

        // Called after successfully submitting text to the program. Suppress
        // only its next matching terminal echo, not later identical output.
        void on_input(const std::string &text, std::uint64_t now_ms);
        // Text was submitted: if no output follows, the shell's prompt is
        // the reply (show_prompt_if_empty). Part of on_input(); on its own
        // after hidden input, which has no echo.
        void expect_reply();
        // `row` is the shell's prompt seen last, with or without a command
        // typed after it.
        bool at_command_line(const std::string &row) const;
        void cancel_input_echo();
        // The PTY's width, for wrapped lines (see TermSanitizer::set_cols).
        // A line longer than it goes out as the rows the terminal showed: an
        // app draws a code block as wide as its longest line, and one of
        // thousands of columns renders as an empty bubble.
        void set_cols(int cols)
        {
            cols_ = cols;
            san_.set_cols(cols);
        }
        // See TermSanitizer::set_rendered (Windows' pseudo console).
        void set_rendered(bool on, int rows) { san_.set_rendered(on, rows); }

        // While the wrapper shows the screen as snapshots, new lines are not
        // mirrored. `keep_pending` = lines already waiting still go out (a
        // full-screen program started after them); otherwise they are dropped
        // (they were an in-place redraw, which the snapshot shows).
        void set_screen_mode(bool on, bool keep_pending);

        // Phone messages ready now: at most one. `final` flushes everything
        // (the child exited). `hold_partial` keeps an unfinished line back:
        // while someone types on the computer it is their echo, not a
        // prompt, and would reach the phone in fragments.
        std::vector<std::string> poll(std::uint64_t now_ms, bool final = false,
                                      bool hold_partial = false);

        // Output is waiting for a message (it may not be due yet).
        bool has_pending() const { return !batch_.empty(); }

        // Earliest time poll() could produce something, or 0 for "no timer".
        // `hold_partial` as poll() will be called with.
        std::uint64_t next_deadline(bool hold_partial = false) const;

        // The last `n` reply lines (plus the current partial line), redacted.
        // Terminal snapshots and prompt detection use the separate Screen
        // model, which retains the original input echoes and prompts.
        std::vector<std::string> tail(std::size_t n) const;
        std::string last_line() const;
        // The idle prompt last recognised by line_output.prompt_patterns
        // (a shell's user and folder), trimmed and redacted; "" before one.
        std::string shell_prompt() const;
        std::uint64_t last_output_ms() const { return last_byte_ms_; }
        // The profile's and --redact patterns applied to one line — for every
        // other view of the screen too (snapshots, guessed cards).
        std::string redact(const std::string &line) const;
        // redact() on multi-line text (a program's own answer), line by line
        // so patterns behave as they do on output.
        std::string redact_text(const std::string &text) const;
        // redact() on screen rows, where `wrapped[i]` = row i continues on
        // row i+1 (the terminal broke one line at its width): such a run is
        // matched as one line, and each row keeps its own text — a match
        // becomes [redacted] in the row it starts on and is cut from the rest.
        std::vector<std::string> redact_rows(const std::vector<std::string> &rows,
                                             const std::vector<bool> &wrapped) const;
        // Per row of `rows`, the bytes a pattern matched, read as
        // redact_rows() reads them (a wrapped run as one line); a row
        // nothing matched has none. Empty when nothing matched at all.
        std::vector<std::vector<bool>> redact_hits(const std::vector<std::string> &rows,
                                                   const std::vector<bool> &wrapped) const;
        // redact() for text read off those rows (a card's question, options,
        // context): where it is drawn, what redact_hits() marks there is cut
        // too, so no piece of a match the terminal wrapped shows. Text not
        // drawn as such (rows joined) loses every marked piece it contains.
        std::string redact_screen_text(const std::string &text, const std::vector<std::string> &rows,
                                       const std::vector<std::vector<bool>> &hits) const;
        bool alt_screen() const { return san_.alt_screen(); }
        // A new line arrived since the caller last looked (prompt generations).
        std::uint64_t line_generation() const { return generation_; }

        struct Stats
        {
            std::uint64_t bytes_in = 0;
            std::uint64_t bytes_sent = 0;
            std::uint64_t lines_omitted = 0;
            std::uint64_t bytes_omitted = 0;
            std::uint64_t binary_bytes = 0;
            std::uint64_t messages = 0;
        };
        const Stats &stats() const { return stats_; }

    private:
        // The message being collected: its first lines, a window of its
        // latest ones, and a count of what fell out between the two. Lines
        // are redacted and neutralised as they come, so the sizes are what
        // the message will hold.
        struct Batch
        {
            std::vector<std::string> head;
            std::size_t head_bytes = 0;
            std::deque<std::string> tail;
            std::size_t tail_bytes = 0;
            std::uint64_t omitted_lines = 0;
            std::uint64_t omitted_bytes = 0;
            std::uint64_t started_ms = 0; // when its first line came
            bool last_blank = false;      // the latest line kept was blank
            bool empty() const { return head.empty() && tail.empty() && omitted_lines == 0; }
        };

        void accept_lines(std::vector<std::string> &lines);
        void add_line(std::string line);
        // A line that is only the shell's prompt seen last (maybe with ^C
        // after it), or blank.
        bool prompt_noise(const std::string &raw) const;
        void release_held_prompt();
        bool matches_prompt(const std::string &line) const;
        static constexpr std::size_t kMaxPromptBytes = 1024;
        std::size_t prompt_suffix_size(const std::string &line) const;
        // The unfinished line is the shell's prompt back (as last seen, or
        // the same prompt in another folder): the command's output ended.
        bool at_shell_prompt() const;
        bool pending_echo_partial() const;
        bool rate_ok(std::uint64_t now_ms);
        // The batch's body budget: what fits one message with its header,
        // its code fence and the omission line.
        std::size_t body_cap() const;
        std::vector<std::string> emit(std::uint64_t now_ms);
        // The bytes of `line` a redact pattern matches.
        std::vector<bool> redact_mask(const std::string &line) const;

        Profile profile_;
        std::string agent_;
        std::vector<std::regex> redact_;
        std::vector<std::regex> prompt_patterns_;
        std::string last_prompt_;
        bool awaiting_input_reply_ = false;
        bool input_has_output_ = false;
        struct InputEcho
        {
            std::string text;
            std::string prefix;
        };
        std::deque<InputEcho> input_echoes_;
        std::uint64_t echo_deadline_ = 0;
        TermSanitizer san_;
        int cols_ = 0; // 0: unknown, lines are not wrapped
        bool suppressed_ = false;
        Batch batch_;
        std::uint64_t lines_added_ = 0; // ever, to the batch
        // prompt_noise() lines after the batch: sent with real output, else
        // dropped once output goes quiet. A bound, should a program print
        // the prompt line over and over.
        std::vector<std::string> held_prompt_;
        static constexpr std::size_t kMaxHeldPrompt = 64;
        std::deque<std::string> tail_;
        std::uint64_t last_byte_ms_ = 0;
        std::uint64_t generation_ = 0;
        std::deque<std::uint64_t> sent_times_;
        std::uint64_t binary_run_ = 0; // binary bytes not yet reported
        // Bytes sent for the current prompt. Past prompt_budget_bytes a
        // program that keeps printing is not split into more messages: the
        // batch waits for a pause (or the end) and keeps its head and tail.
        std::size_t prompt_sent_ = 0;
        // This prompt's output already went out past the rate once, for an
        // unfinished line the program went quiet on.
        bool past_rate_ = false;
        Stats stats_;
    };

} // namespace yrun
