// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Screen parsers for guessed question cards.
//
// detect_prompt asks the parsers a profile names (asks.parsers). Each parser
// is one translation unit under src/parsers/ and sees only the screen model
// plus the profile's ask rules. The generic `line` parser reads ordinary
// scrolling CLIs. Full-screen agents (claude, opencode, crush, and the shared menu
// and buttons readers) are separate parsers, because each one draws its
// question differently.
//
// Adding a parser does not change detection, the wrapper, or the other
// parsers:
//
//   1. Add src/parsers/<name>.cpp. It subclasses PromptParser, returns
//      "<name>" from name(), and defines `void register_<name>_parser()`
//      in namespace yrun (the file name, without .cpp, is the symbol).
//   2. Re-run CMake. It globs src/parsers/*.cpp and generates the call.
//   3. Name it from a profile: "asks": { "parsers": ["<name>"], ... }.
//      `y-run check-profile` rejects a name that was not registered.
//
// A parser returns nullopt when the screen is not its prompt. The first
// parser in the profile's list that returns a prompt wins. Set the prompt's
// signature with set_prompt_signature before returning, and `form` for a
// question of a multi-question form (its tab labels).
#pragma once

#include "detect.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace yrun
{
    // One settled screen. The vectors belong to the caller and stay alive
    // for the parse call only.
    struct ScreenScan
    {
        const std::vector<std::string> &rows;
        int cursor_row = -1;
        const std::vector<std::vector<std::uint32_t>> &backgrounds;
        const DetectedPrompt *open = nullptr; // see detect_prompt
    };

    class PromptParser
    {
    public:
        virtual ~PromptParser() = default;
        virtual const char *name() const = 0;
        // nullopt: this screen is not a prompt this parser understands.
        virtual std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const = 0;
    };

    void register_prompt_parser(std::unique_ptr<PromptParser> parser);
    const PromptParser *find_prompt_parser(std::string_view name);
    // Registered names, sorted.
    std::vector<std::string> prompt_parser_names();

    // The screen's width in columns (from its backgrounds, else its widest
    // row), and a row cut at a column: for agents that draw a sidebar on the
    // same rows on a wide screen (crush, OpenCode).
    int screen_columns(const ScreenScan &scan);
    std::string cut_at_column(const std::string &row, int column);

    // Option labels and the descriptions under them start at one column, so
    // only the row above tells a wrapped label from a description: a label
    // wraps only where it reached the edge.
    //
    // text_edge: where the text of `raw` (a row as drawn) must stop, in
    // phone_row() columns — the screen's width or, inside a box ("│ text │"),
    // the box's inside.
    // wraps_onto: `row` (phone_row text) is the rest of `above`, not a line
    // of its own — its first word would not have fitted after `above`.
    // Programs keep a margin of a column or two from the edge (Ink's
    // padding), so the edge counts a few columns short.
    int text_edge(const std::string &raw, int screen_cols);
    bool wraps_onto(const std::string &above, const std::string &row, int edge);
    // Rows an option may take under its first one (its label wrapped, then
    // its description). A longer option ends the menu there, and a menu cut
    // short gets no card.
    inline constexpr int kOptionRows = 8;

    // The shared readers. A parser calls the ones its layout is built on
    // (claude calls parse_menu; opencode calls parse_buttons for its
    // permission row) and does its own reading beside them.
    std::optional<DetectedPrompt> parse_yes_no(const ScreenScan &scan, const AskRules &rules);
    std::optional<DetectedPrompt> parse_menu(const ScreenScan &scan, const AskRules &rules);
    std::optional<DetectedPrompt> parse_buttons(const ScreenScan &scan, const AskRules &rules);

} // namespace yrun
