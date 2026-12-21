// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Generic scanner for a CLI that scrolls (a shell, a script, apt, a
// line-oriented agent). The prompt is the row the cursor waits on, not a
// full-screen dialog:
//
//   yes/no     the profile's [y/N] patterns, including lettered options;
//   inline     "Overwrite? [1] yes [2] no [3] always:" on that one row;
//   stacked    a 1..N list directly above a row that is waiting for the
//              choice ("Choice [1-2]:", "Which database?").
//
// A bare "?", a shell prompt, and a numbered list left behind in the
// scrollback are not cards. Full-screen agents are not this parser's job.
#include "parser.h"

#include "common.h"
#include "screen.h"

#include <cctype>

namespace yrun
{
    namespace
    {
        struct Item
        {
            int number = 0;
            std::string label;
        };

        bool shell_prompt(const std::string &row)
        {
            const std::string t = trim(row);
            if (t.empty())
                return false;
            const char c = t.back();
            if (c == '$' || c == '#' || c == '%')
                return true;
            return t == ">";
        }

        // A whole word, so "center" is not "enter" and "optional" is not "option".
        bool has_word(const std::string &lowered, const char *word)
        {
            const std::size_t n = std::char_traits<char>::length(word);
            for (std::size_t at = 0; (at = lowered.find(word, at)) != std::string::npos; at += n)
            {
                const bool left = at == 0 || !std::isalpha(static_cast<unsigned char>(lowered[at - 1]));
                const bool right = at + n >= lowered.size() ||
                                   !std::isalpha(static_cast<unsigned char>(lowered[at + n]));
                if (left && right)
                    return true;
            }
            return false;
        }

        // A row that is asking for a choice, not merely ending in punctuation.
        bool waiting_prompt(const std::string &row)
        {
            const std::string t = trim(row);
            if (t.size() < 2 || t.size() > 160 || shell_prompt(t))
                return false;
            const bool punct = t.back() == '?' || t.back() == ':';
            const std::string l = lower(t);
            bool word = false;
            for (const char *w : {"choice", "select", "option", "pick", "which", "enter", "answer"})
                word = word || has_word(l, w);
            // "[1-2]" / "(1-3)" / "1-2:" — a choice range, not "1 - 2 files".
            bool ranged = false;
            for (std::size_t i = 0; i < t.size() && !ranged; ++i)
            {
                if (t[i] != '1')
                    continue;
                const bool bracket = i > 0 && (t[i - 1] == '[' || t[i - 1] == '(');
                std::size_t j = i + 1;
                while (j < t.size() && t[j] == ' ')
                    ++j;
                if (j >= t.size() || t[j] != '-')
                    continue;
                ++j;
                while (j < t.size() && t[j] == ' ')
                    ++j;
                if (j >= t.size() || !std::isdigit(static_cast<unsigned char>(t[j])))
                    continue;
                while (j < t.size() && std::isdigit(static_cast<unsigned char>(t[j])))
                    ++j;
                if (j < t.size() && (t[j] == ']' || t[j] == ')'))
                    ++j;
                while (j < t.size() && t[j] == ' ')
                    ++j;
                const bool endish = j >= t.size() || t[j] == ':' || t[j] == '?';
                ranged = bracket || endish;
            }
            if (ranged)
                return true;
            return word && punct;
        }

        // "1. label" or "1) label" at the start (indent allowed). One digit.
        bool parse_item(const std::string &row, Item *item)
        {
            int i = 0;
            while (static_cast<std::size_t>(i) < row.size() && row[static_cast<std::size_t>(i)] == ' ')
                ++i;
            if (static_cast<std::size_t>(i) >= row.size())
                return false;
            const char digit = row[static_cast<std::size_t>(i)];
            if (digit < '1' || digit > '9')
                return false;
            int j = i + 1;
            if (static_cast<std::size_t>(j) < row.size() &&
                std::isdigit(static_cast<unsigned char>(row[static_cast<std::size_t>(j)])))
                return false;
            if (static_cast<std::size_t>(j) >= row.size())
                return false;
            const char mark = row[static_cast<std::size_t>(j)];
            if (mark != '.' && mark != ')')
                return false;
            ++j;
            if (static_cast<std::size_t>(j) >= row.size() || row[static_cast<std::size_t>(j)] != ' ')
                return false;
            while (static_cast<std::size_t>(j) < row.size() && row[static_cast<std::size_t>(j)] == ' ')
                ++j;
            const std::string label = trim(row.substr(static_cast<std::size_t>(j)));
            if (label.empty() || label.size() > 120)
                return false;
            item->number = digit - '0';
            item->label = label;
            return true;
        }

        std::vector<std::string> norm_rows(const ScreenScan &scan)
        {
            std::vector<std::string> norm;
            norm.reserve(scan.rows.size());
            for (const auto &r : scan.rows)
                norm.push_back(phone_row(r));
            return norm;
        }

        DetectedPrompt from_items(const std::vector<std::string> &norm, const std::vector<Item> &items, int first,
                                  const std::string &cursor_row)
        {
            int nearest = -1;
            int qmark = -1;
            int seen = 0;
            int blanks = 0;
            for (int r = first - 1; r >= 0 && seen < 4; --r)
            {
                const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                if (t.empty() || is_rule_row(t))
                {
                    if (++blanks >= 2)
                        break;
                    continue;
                }
                blanks = 0;
                ++seen;
                if (nearest < 0)
                    nearest = r;
                if (qmark < 0 && t.find('?') != std::string::npos)
                    qmark = r;
            }
            // A "?" above the list asks; otherwise the row waiting for the
            // choice does ("Choice [1-2]:"), and the row above the list (often
            // the command that asks: "$ ./setup.sh") is what it is about.
            DetectedPrompt p;
            p.kind = "line";
            if (qmark >= 0)
            {
                p.question = trim(norm[static_cast<std::size_t>(qmark)]);
                for (int r = qmark + 1; r < first; ++r)
                {
                    const std::string t = trim(norm[static_cast<std::size_t>(r)]);
                    if (!t.empty() && !is_rule_row(t))
                        p.detail.push_back(t);
                }
            }
            else
            {
                p.question = cursor_row;
                if (nearest >= 0)
                    p.detail.push_back(trim(norm[static_cast<std::size_t>(nearest)]));
            }
            for (const auto &it : items)
            {
                p.labels.push_back(it.label);
                p.keys.push_back(std::to_string(it.number));
            }
            set_prompt_signature(p);
            return p;
        }

        bool consecutive(const std::vector<Item> &items)
        {
            if (items.size() < 2 || items.size() > 9)
                return false;
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (items[i].number != static_cast<int>(i) + 1)
                    return false;
            }
            return true;
        }

        // "[1] yes [2] no" or "(1) yes (2) no" on the cursor row.
        std::optional<DetectedPrompt> inline_choices(const std::string &row)
        {
            const std::string t = trim(row);
            if (t.size() > 200)
                return std::nullopt;
            struct Hit
            {
                int number = 0;
                std::string label;
                std::size_t at = 0;
            };
            std::vector<Hit> hits;
            for (std::size_t i = 0; i + 2 < t.size(); ++i)
            {
                const char open = t[i];
                if (open != '[' && open != '(')
                    continue;
                const char digit = t[i + 1];
                const char close = t[i + 2];
                if (digit < '1' || digit > '9')
                    continue;
                if (!((open == '[' && close == ']') || (open == '(' && close == ')')))
                    continue;
                std::size_t j = i + 3;
                while (j < t.size() && t[j] == ' ')
                    ++j;
                std::size_t k = j;
                while (k < t.size() && t[k] != '[' && t[k] != '(' && t[k] != '/')
                    ++k;
                std::string label = trim(t.substr(j, k - j));
                while (!label.empty() && (label.back() == ':' || label.back() == '?' || label.back() == ','))
                    label.pop_back();
                label = trim(label);
                if (label.empty() || label.size() > 40)
                {
                    i = k > i ? k - 1 : i;
                    continue;
                }
                int words = 1;
                for (const char c : label)
                    words += c == ' ' ? 1 : 0;
                if (words > 4)
                {
                    i = k > i ? k - 1 : i;
                    continue;
                }
                hits.push_back({digit - '0', label, i});
                i = k > i ? k - 1 : i;
            }
            if (hits.size() < 2 || hits.size() > 9)
                return std::nullopt;
            for (std::size_t n = 0; n < hits.size(); ++n)
            {
                if (hits[n].number != static_cast<int>(n) + 1)
                    return std::nullopt;
            }
            // "see [1] and [2] in the log:" is a sentence, and
            // "user@mac:~/src$ grep '[1] fix [2] docs'" a command being typed.
            // The words in front of the first option have to be the question:
            // a "?" in them, a ":" ending them ("Mode:"), or a choice word
            // that is their last word ("Select") or that the row's closing
            // "?" or ":" belongs to. A ":" inside them (a path, a time) is not.
            const std::string prefix = trim(t.substr(0, hits.front().at));
            bool asks = prefix.find('?') != std::string::npos || (!prefix.empty() && prefix.back() == ':') ||
                        waiting_prompt(prefix);
            const std::string l = lower(prefix);
            const std::size_t space = l.rfind(' ');
            const std::string last_word = space == std::string::npos ? l : l.substr(space + 1);
            const bool row_asks = t.back() == '?' || t.back() == ':';
            for (const char *w : {"choice", "select", "option", "pick", "which", "enter", "answer"})
                asks = asks || last_word == w || (row_asks && has_word(l, w));
            if (!asks)
                return std::nullopt;
            DetectedPrompt p;
            p.kind = "line";
            p.question = prefix.size() >= 2 ? prefix : t;
            for (const auto &h : hits)
            {
                p.labels.push_back(h.label);
                p.keys.push_back(std::to_string(h.number));
            }
            set_prompt_signature(p);
            return p;
        }

        std::optional<DetectedPrompt> stacked_choices(const std::vector<std::string> &norm, int cursor)
        {
            if (cursor < 0 || cursor >= static_cast<int>(norm.size()))
                return std::nullopt;
            const std::string cursor_row = trim(norm[static_cast<std::size_t>(cursor)]);
            if (!waiting_prompt(cursor_row))
                return std::nullopt;
            int end = cursor - 1;
            int blanks = 0;
            while (end >= 0 && trim(norm[static_cast<std::size_t>(end)]).empty())
            {
                ++blanks;
                --end;
            }
            if (end < 0 || blanks > 1)
                return std::nullopt;
            std::vector<Item> rev;
            for (int r = end; r >= 0; --r)
            {
                if (trim(norm[static_cast<std::size_t>(r)]).empty())
                    break;
                Item item;
                if (!parse_item(norm[static_cast<std::size_t>(r)], &item))
                    break;
                rev.push_back(std::move(item));
            }
            if (rev.size() < 2)
                return std::nullopt;
            std::vector<Item> items(rev.rbegin(), rev.rend());
            if (!consecutive(items))
                return std::nullopt;
            const int first = end - static_cast<int>(items.size()) + 1;
            return from_items(norm, items, first, cursor_row);
        }

        class LineParser : public PromptParser
        {
        public:
            const char *name() const override { return "line"; }
            std::optional<DetectedPrompt> parse(const ScreenScan &scan, const AskRules &rules) const override
            {
                if (auto yes = parse_yes_no(scan, rules))
                    return yes;
                const auto norm = norm_rows(scan);
                if (scan.cursor_row >= 0 && scan.cursor_row < static_cast<int>(norm.size()))
                {
                    if (auto in = inline_choices(norm[static_cast<std::size_t>(scan.cursor_row)]))
                        return in;
                }
                return stacked_choices(norm, scan.cursor_row);
            }
        };
    } // namespace

    void register_line_parser() { register_prompt_parser(std::make_unique<LineParser>()); }

} // namespace yrun
