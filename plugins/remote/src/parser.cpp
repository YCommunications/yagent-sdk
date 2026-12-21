// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Parser registry — see parser.h. Registration is generated: each
// src/parsers/<name>.cpp defines register_<name>_parser(), and CMake writes
// register_builtin_parsers() to call them. Nothing here lists the parsers.
#include "parser.h"

#include "common.h"
#include "screen.h"

#include <algorithm>
#include <mutex>

namespace yrun
{
    // Generated from src/parsers/*.cpp. Defined in the build directory.
    void register_builtin_parsers();

    namespace
    {
        std::vector<std::unique_ptr<PromptParser>> &slot()
        {
            static std::vector<std::unique_ptr<PromptParser>> parsers;
            return parsers;
        }

        void ensure()
        {
            // Set the flag before registering: a parser's constructor must
            // not call find_prompt_parser, but register_prompt_parser runs
            // while this is on the stack and must not re-enter.
            static std::once_flag once;
            std::call_once(once, []
                           { register_builtin_parsers(); });
        }
    } // namespace

    void register_prompt_parser(std::unique_ptr<PromptParser> parser)
    {
        if (!parser || !parser->name() || parser->name()[0] == '\0')
            return;
        for (const auto &have : slot())
        {
            if (have->name() == std::string_view{parser->name()})
                return; // the first registration of a name wins
        }
        slot().push_back(std::move(parser));
    }

    const PromptParser *find_prompt_parser(std::string_view name)
    {
        ensure();
        for (const auto &parser : slot())
        {
            if (parser->name() == name)
                return parser.get();
        }
        return nullptr;
    }

    int screen_columns(const ScreenScan &scan)
    {
        int cols = 0;
        for (const auto &bgs : scan.backgrounds)
            cols = std::max(cols, static_cast<int>(bgs.size()));
        if (cols == 0)
        {
            for (const auto &r : scan.rows)
                cols = std::max(cols, display_width(r));
        }
        return cols;
    }

    std::string cut_at_column(const std::string &row, int column)
    {
        int x = 0;
        std::size_t i = 0;
        while (i < row.size())
        {
            const auto lead = static_cast<unsigned char>(row[i]);
            const std::size_t len = lead < 0x80 ? 1 : lead >= 0xF0 ? 4
                                                  : lead >= 0xE0   ? 3
                                                  : lead >= 0xC0   ? 2
                                                                   : 1;
            const std::u32string cp = to_utf32(row.substr(i, len));
            const int w = cp.empty() ? 1 : std::max(cell_width(cp[0]), 1);
            if (x + w > column)
                break;
            x += w;
            i += len;
        }
        return row.substr(0, i);
    }

    int text_edge(const std::string &raw, int screen_cols)
    {
        auto side = [](char32_t cp)
        { return cp == 0x2502 || cp == 0x2503 || cp == 0x2551; }; // │ ┃ ║, as phone_row()
        int col = 0, left = -1, right = -1;
        char32_t last = 0;
        int last_col = -1;
        for (const char32_t cp : to_utf32(raw))
        {
            if (cp != U' ')
            {
                if (left < 0 && last_col < 0 && side(cp))
                    left = col;
                last = cp;
                last_col = col;
            }
            col += std::max(cell_width(cp), 1);
        }
        if (left < 0)
            return screen_cols;
        if (last_col > left && side(last))
            right = last_col;
        // phone_row() drops the edge and one space after it; a space
        // also pads the text from the right edge.
        return right > left ? right - left - 3 : screen_cols - left - 2;
    }

    bool wraps_onto(const std::string &above, const std::string &row, int edge)
    {
        constexpr int kWrapSlack = 3;
        const std::string first = trim(row);
        const std::string word = first.substr(0, first.find(' '));
        std::string end = above;
        while (!end.empty() && end.back() == ' ')
            end.pop_back();
        return display_width(end) + 1 + display_width(word) > edge - kWrapSlack;
    }

    std::vector<std::string> prompt_parser_names()
    {
        ensure();
        std::vector<std::string> names;
        names.reserve(slot().size());
        for (const auto &parser : slot())
            names.emplace_back(parser->name());
        std::sort(names.begin(), names.end());
        return names;
    }

} // namespace yrun
