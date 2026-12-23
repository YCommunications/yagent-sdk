// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Guessed question cards.
//
// Reads the screen model, never the raw byte stream. A profile names the
// screen parsers to try (asks.parsers); the first one that recognises a
// prompt wins. Parsers live in src/parsers/ — one file per layout — so a new
// full-screen CLI is a new file plus a profile, not a change to this path.
//
// Built in:
//
//   line    — any non-full-screen CLI: a "[y/N]" row the cursor waits on, or
//             a short numbered choice list sitting on that row;
//   yes_no  — the "[y/N]" half of line, on its own (aider's lettered prompts);
//   menu    — a numbered menu ("❯ 1. Yes / 2. No") with exactly one selected
//             row, under a question; or, with `unselected` marks, a menu of
//             marked rows ("● Allow / ○ Deny");
//   claude  — Claude Code. The same menu reader, with this profile's rules
//             (checkboxes, "Type something.", preview panels). Claude-only
//             screens are tried in src/parsers/claude.cpp first;
//   codex   — Codex CLI approvals, numbered questions, list popups and the
//             questions it prints without waiting for an answer;
//   copilot — GitHub Copilot CLI approvals and question forms;
//   agy — Google Antigravity CLI approvals and questions;
//   buttons — one of the profile's button sets side by side on a row;
//   opencode— OpenCode's question dialog, then its permission buttons;
//   crush   — Crush's tabbed question form, then its button dialogs;
//   qwen    — Qwen Code's tabbed question form, then its menus.
//
// With no asks.parsers list, the order is the one profiles used before
// parsers had names: menu, then buttons, then yes/no, each only when its
// section is present.
//
// Anything else is "unsure": the wrapper then sends at most an "input may be
// needed" notice, never a card. A trailing "?" or an idle screen alone is not
// a prompt. The detection is pure (rows in, prompt out) so the fixtures in
// test/test_y_run.cpp pin it.
#pragma once

#include "common.h"
#include "profile.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace yrun
{
    // A question the program printed while it keeps taking messages.
    struct OpenQuestion
    {
        std::string title;
        std::vector<std::string> options; // suggestions; empty: free text only

        bool operator==(const OpenQuestion &) const = default;
    };

    struct DetectedPrompt
    {
        // "yes_no" | "menu" | "buttons" | "line" | "text": a field waiting for
        // typed text (no options; the answer is typed there, then submitted) |
        // "secret": the same, with the input hidden (a password) |
        // "questions": see `questions`.
        std::string kind;
        std::string question;            // the question row
        std::vector<std::string> detail; // rows above it: what is being asked about
        std::vector<std::string> labels; // in order; an empty menu blocks typing but offers no answers
        // Per option, the text drawn under its label (Claude's, Qwen's,
        // OpenCode's and Crush's option descriptions); "" for none. Empty
        // when no option has one; otherwise one per label.
        std::vector<std::string> descriptions;
        // Per option, the keys that answer it, when the prompt says (an
        // "(X)word" letter, a button's own key, a parser's keys for a menu
        // option); empty otherwise.
        std::vector<std::string> keys;
        int cursor = -1; // menu, buttons: index of the selected option (-1: not told)
        // Menu: the option that takes typed text, or -1. Like `cursor` it
        // counts the menu's rows from the top, so it may lie past `labels`
        // (a checkbox menu lists only its checkboxes).
        int text_option = -1;
        // Menu answered with the arrow keys: moving to `text_option` opens its
        // field already (Copilot). Enter there would submit the empty field.
        // Off: Enter picks the option, like any other.
        bool text_opens_on_move = false;
        // Checkbox menu: several options at once. `checked` per option;
        // `submit` = the row that sends them, counted like `cursor` (which
        // is `submit` while that row is selected).
        bool multi = false;
        std::vector<bool> checked;
        int submit = -1;
        // Menu: a box is drawn beside the options (Claude's previews).
        bool panel = false;
        // Multi-select answered by typing each option's number (OpenCode's
        // question dialog), then `submit_keys` (move to Confirm and press
        // Enter). Off: the arrow-key toggle the menu rules describe.
        bool digit_toggle = false;
        // With digit_toggle: keys after each number. Empty: the number itself
        // toggles (OpenCode). Qwen's number only moves there; Space toggles.
        // Without: the key that toggles the highlighted option, in place of
        // the profile's checkbox toggle (Copilot's Space).
        std::string toggle_keys;
        std::vector<std::string> submit_keys;
        // The text option's field is open and a number would be typed into
        // it: only text can answer now (Antigravity).
        bool text_only = false;
        // Menu: the number only moves the selection, Enter picks (Qwen's
        // Submit tab) — as beside a `panel`.
        bool number_moves = false;
        // A question of a multi-question form: the same text for each of its
        // questions (its tab labels, without marks that change as they are
        // answered); empty for a lone question. Moving between the questions
        // of a form does not withdraw cards on the phone.
        std::string form;
        // Zero-based position of the selected tab, or -1 when not shown.
        // Different tabs can have identical questions, choices and headers.
        int active_tab = -1;
        // Kind "questions": open questions above the program's input box
        // (Codex's request_user_input_async). No key picks an answer and
        // nothing waits for one: the answers are sent as a message. They stay
        // open while the transcript scrolls them away, until the next user
        // message. `asked_after` is the message they follow.
        std::vector<OpenQuestion> questions;
        std::string asked_after;
        // Identity of the prompt on this tab. Moving the cursor or toggling
        // checkmarks does not change it.
        std::string signature;
    };

    // A context row as the signature sees it: what ticks while the program
    // waits — a spinner's row, an elapsed time ("12s", "1m 5s"), a token
    // count — is not part of the question. "" = leave the row out.
    std::string signature_row(const std::string &row);

    // Fills `signature` from kind, detail, question, labels, descriptions and tab.
    // Parsers call this once the prompt is complete. Checkmarks, the
    // cursor and ticking context (signature_row) are left out. Drops
    // `descriptions` when every one is empty.
    inline void set_prompt_signature(DetectedPrompt &p)
    {
        if (std::all_of(p.descriptions.begin(), p.descriptions.end(), [](const std::string &d)
                        { return d.empty(); }))
            p.descriptions.clear();
        else
            p.descriptions.resize(p.labels.size());
        auto join = [](const std::vector<std::string> &v)
        {
            std::string out;
            for (const auto &s : v)
            {
                if (!out.empty())
                    out += "\x1e";
                out += s;
            }
            return out;
        };
        std::vector<std::string> context;
        for (const auto &row : p.detail)
        {
            if (std::string r = signature_row(row); !r.empty())
                context.push_back(std::move(r));
        }
        p.signature = p.kind + "\x1f" + join(context) + "\x1f" + p.question + "\x1f" + join(p.labels);
        if (!p.descriptions.empty())
            p.signature += "\x1f" + join(p.descriptions);
        if (p.active_tab >= 0)
            p.signature += "\x1d" + std::to_string(p.active_tab);
    }

    // `rows` are the screen's text rows (Screen::text_rows), `cursor_row` the
    // row the cursor is on, `backgrounds` its Screen::background_rows (only
    // buttons need them: without, no button is told selected). `open`: the
    // "questions" prompt found before, if any; its questions may have
    // scrolled off the screen since. `hidden`: the terminal's input mode.
    // `wrapped`: Screen::wrapped_rows(), to read a question longer than the
    // terminal is wide ("Enter passphrase for key ...:") whole.
    std::optional<DetectedPrompt> detect_prompt(const std::vector<std::string> &rows,
                                                int cursor_row,
                                                const AskRules &rules,
                                                const std::vector<std::vector<std::uint32_t>> &backgrounds = {},
                                                const DetectedPrompt *open = nullptr,
                                                HiddenInput hidden = HiddenInput::No,
                                                const std::vector<bool> &wrapped = {});

    // Hidden input no rule recognises, when someone tries to answer it: the
    // rows above the cursor are all there is to say what it is.
    DetectedPrompt unnamed_secret(const std::vector<std::string> &rows, int cursor_row);

    // The keys that answer option `index` (0-based) of `p`, as chunks to be
    // written one at a time. `line_input` = the terminal reads whole lines
    // (canonical mode), so a yes/no answer needs Enter; a program reading
    // single keys gets the key alone. Empty when the index is out of range.
    std::vector<std::string> answer_keys(const DetectedPrompt &p, std::size_t index,
                                         const AskRules &rules, bool line_input);

    // Text typed into a menu's text option replaces its label on the screen
    // ("Type something." → what was typed). `before`, the menu detected
    // before — otherwise the same, with that option still selected — says
    // which option it is: `p.text_option` is set from it.
    void keep_text_option(DetectedPrompt &p, const std::optional<DetectedPrompt> &before);

    // A checkbox menu: the keys that leave exactly the options `chosen`
    // (0-based) checked, then send them — the selection moved with the
    // arrow keys, `toggle` (or the parser's `toggle_keys`) on each option
    // that changes, Enter on the submit row. Empty unless `p` is one whose
    // selection and submit row are known.
    std::vector<std::string> answer_keys_multi(const DetectedPrompt &p, const std::vector<std::size_t> &chosen,
                                               const AskRules &rules);

} // namespace yrun
