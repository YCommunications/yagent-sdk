// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Phone command parsing — see control.h.
#include "control.h"
#include "common.h"
#include "profile.h"

#include <algorithm>
#include <cctype>
#include <optional>

namespace yrun
{
    namespace
    {
        // "/name rest" → (name, rest). rest keeps its inner whitespace.
        void split_head(const std::string &body, std::string &name, std::string &rest)
        {
            std::size_t i = 1;
            while (i < body.size() && body[i] != ' ' && body[i] != '\t' && body[i] != '\n')
                ++i;
            name = body.substr(1, i - 1);
            rest = i < body.size() ? trim(body.substr(i + 1)) : std::string{};
        }

        // "<handle> --text something" or "<handle> something" → (handle, text).
        void handle_and_text(const std::string &rest, std::string &handle, std::string &text)
        {
            std::size_t i = 0;
            while (i < rest.size() && rest[i] != ' ' && rest[i] != '\t')
                ++i;
            handle = rest.substr(0, i);
            std::string tail = i < rest.size() ? trim(rest.substr(i + 1)) : std::string{};
            // "--text" — also as a phone keyboard writes it ("—text").
            std::size_t opt_end = 0;
            while (opt_end < tail.size() && tail[opt_end] != ' ' && tail[opt_end] != '\t')
                ++opt_end;
            if (lower(option_dashes(tail.substr(0, opt_end))) == "--text")
                tail = strip_outer_quotes(trim(tail.substr(opt_end)));
            text = tail;
        }

        bool looks_like_handle(const std::string &s)
        {
            return (starts_with(s, "r-") || starts_with(s, "R-")) && s.size() >= 6;
        }

        // ---- Key sequences: "\esc :q! \return", "/ctrl+x /ctrl+s" ----

        // xterm's modifier bits: an arrow with modifiers is CSI 1;<1+mods>A.
        constexpr int kShift = 1, kAlt = 2, kCtrl = 4;

        bool is_alnum(char ch) { return std::isalnum(static_cast<unsigned char>(ch)) != 0; }
        bool is_space(char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; }

        // The letters at s[i], lower-cased: a key's or a modifier's name.
        std::string word_at(const std::string &s, std::size_t i)
        {
            std::size_t j = i;
            while (j < s.size() && std::isalpha(static_cast<unsigned char>(s[j])))
                ++j;
            return lower(s.substr(i, j - i));
        }

        int modifier(const std::string &w)
        {
            if (w == "ctrl")
                return kCtrl;
            if (w == "alt" || w == "cmd") // Command reaches a terminal program only as Meta
                return kAlt;
            return w == "shift" ? kShift : 0;
        }

        bool named_key(const std::string &w)
        {
            static const char *const kNames[] = {"esc", "return", "enter", "tab", "space",
                                                 "backspace", "up", "down", "left", "right"};
            for (const char *n : kNames)
            {
                if (w == n)
                    return true;
            }
            return false;
        }

        // A key of its own: "\esc", "/return", "\tab", "/up". space and
        // backspace only follow a modifier ("\ctrl space").
        bool lone_key(const std::string &w)
        {
            return w == "esc" || w == "return" || w == "enter" || w == "tab" || w == "up" || w == "down" ||
                   w == "left" || w == "right";
        }

        // What a terminal sends for `key` (a name above, or one printable
        // character) with `mods`; nullopt when it has no way to send it.
        std::optional<std::string> key_bytes(const std::string &key, int mods)
        {
            static const std::pair<const char *, char> kArrows[] = {
                {"up", 'A'}, {"down", 'B'}, {"right", 'C'}, {"left", 'D'}};
            for (const auto &[name, final] : kArrows)
            {
                if (key == name)
                    return mods ? "\x1b[1;" + std::to_string(1 + mods) + final : std::string("\x1b[") + final;
            }
            // Alt is Meta: Esc before the key.
            const std::string meta = mods & kAlt ? "\x1b" : "";
            const bool ctrl = mods & kCtrl, shift = mods & kShift;
            if (key == "return" || key == "enter")
            {
                if (ctrl)
                    return std::nullopt;
                // A terminal sends Shift+Enter as plain Enter, which submits.
                // Meant is a new line: Esc+Enter, what Option+Enter sends, is
                // one in Claude.
                return shift ? "\x1b\r" : meta + "\r";
            }
            if (key == "tab")
            {
                if (ctrl)
                    return std::nullopt;
                return meta + (shift ? "\x1b[Z" : "\t");
            }
            if (key == "esc" || key == "backspace")
            {
                if (ctrl)
                    return std::nullopt;
                return meta + (key == "esc" ? "\x1b" : "\x7f");
            }
            if (key == "space")
                return meta + (ctrl ? std::string(1, '\0') : " ");
            if (key.size() != 1)
                return std::nullopt;
            if (ctrl)
            {
                // A letter (any case), @ [ \ ] ^ _ or ?.
                const auto b = decode_keys("^" + key);
                if (!b || b->size() != 1)
                    return std::nullopt;
                return meta + *b;
            }
            if (shift && !std::isalpha(static_cast<unsigned char>(key[0])))
                return std::nullopt; // the shifted symbol depends on the keyboard
            return meta + (shift ? std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(key[0])))) : key);
        }

        // "^C" for a Ctrl letter, as before; otherwise "Ctrl+Alt+Up", "Alt+b".
        std::string key_name(const std::string &key, int mods)
        {
            std::string k = key;
            if (key.size() > 1 || mods & (kCtrl | kShift)) // "Tab", "^C", "Shift+A"; Alt+b keeps its case
                k[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(k[0])));
            if (mods == kCtrl && key.size() == 1)
                return "^" + k;
            return std::string(mods & kCtrl ? "Ctrl+" : "") + (mods & kAlt ? "Alt+" : "") +
                   (mods & kShift ? "Shift+" : "") + k;
        }

        std::string key_usage(int mod)
        {
            if (mod == kCtrl)
                return "usage: /ctrl <key> [<run-handle>]. For example, /ctrl c (or /ctrl+c, \\ctrl-c) sends Ctrl-C. "
                       "Use a letter, one of @ [ \\ ] ^ _ ?, space, or up, down, left, right.";
            if (mod == kShift)
                return "usage: /shift <key>. For example, /shift+tab. Use a letter, or tab, enter, up, down, left, right.";
            return "usage: /alt <key> (/cmd is sent as Alt). For example, /alt b or /alt+enter. Use a letter, digit "
                   "or symbol, or tab, enter, esc, space, backspace, up, down, left, right.";
        }

        struct KeyToken
        {
            enum
            {
                NotKey, // not ours: "/escape", "/alternate", "\n"
                Bad,    // ours, but no key: "/ctrl 5"
                Key,
            } scan = NotKey;
            std::size_t end = 0;
            KeyPress press;
            std::string error;
        };

        // The key written at s[i] ('\' or '/'): a name followed by no letter
        // or digit ("\esc", "\return!"), or modifiers and a key with any one
        // character, or spaces, between them ("\ctrl+x", "/ctrl X", "\ctrl
        // ^C", "\ctrl-alt-x").
        KeyToken key_token(const std::string &s, std::size_t i)
        {
            KeyToken t;
            std::size_t p = i + 1;
            std::string w = word_at(s, p);
            const bool word_ends = p + w.size() == s.size() || !is_alnum(s[p + w.size()]);
            if (lone_key(w) && word_ends)
            {
                t.scan = KeyToken::Key;
                t.end = p + w.size();
                t.press = {*key_bytes(w, 0), key_name(w, 0)};
                return t;
            }
            const int first = modifier(w);
            if (!first || !word_ends)
                return t;
            t.scan = KeyToken::Bad;
            t.error = key_usage(first);
            int mods = first;
            p += w.size();
            auto skip_spaces = [&](std::size_t at)
            {
                while (at < s.size() && is_space(s[at]))
                    ++at;
                return at;
            };
            std::string unsendable; // a key read that has no bytes: "Ctrl+Tab"
            for (;;)
            {
                // Where the next modifier or the key may start: after spaces,
                // or after one other character (a UTF-8 one too: "\ctrl—c").
                std::vector<std::size_t> at;
                const std::size_t q = skip_spaces(p);
                if (q > p)
                    at.push_back(q);
                if (q < s.size() && !is_alnum(s[q]))
                {
                    const auto lead = static_cast<unsigned char>(s[q]);
                    const std::size_t len = lead < 0x80 ? 1 : lead >= 0xF0 ? 4
                                                          : lead >= 0xE0   ? 3
                                                                           : 2;
                    at.push_back(skip_spaces(std::min(q + len, s.size())));
                }
                bool chained = false;
                for (const std::size_t a : at)
                {
                    w = word_at(s, a);
                    const std::size_t e = a + w.size();
                    if (modifier(w) && e < s.size() && !is_alnum(s[e]))
                    {
                        mods |= modifier(w);
                        p = e;
                        chained = true;
                        break;
                    }
                    std::string key;
                    std::size_t end = 0;
                    if (named_key(w) && (e == s.size() || !is_alnum(s[e])))
                        key = w, end = e;
                    else if (a < s.size() && s[a] > ' ' && s[a] < 0x7f &&
                             (a + 1 == s.size() || is_space(s[a + 1]) || s[a + 1] == '\\'))
                        key = s.substr(a, 1), end = a + 1;
                    if (key.empty())
                        continue;
                    const auto bytes = key_bytes(key, mods);
                    if (!bytes)
                    {
                        // "\ctrl + c": "+" is not the key, "c" may be.
                        if (unsendable.empty())
                            unsendable = key_name(key, mods);
                        continue;
                    }
                    t.scan = KeyToken::Key;
                    t.end = end;
                    t.press = {*bytes, key_name(key, mods)};
                    return t;
                }
                if (!chained)
                {
                    if (!unsendable.empty())
                        t.error = unsendable + " cannot be sent to a terminal program. " + t.error;
                    return t;
                }
            }
        }

        // A message that starts with a key: the keys, and the text between
        // them, in order. "\key" is a key anywhere; "/key" only as a word of
        // its own, so a path (src/tab) stays text. Spaces around a key only
        // separate it. nullopt: the message does not start with a key.
        std::optional<Command> parse_keys(const std::string &body)
        {
            if (body.empty() || (body[0] != '\\' && body[0] != '/'))
                return std::nullopt;
            Command c;
            std::size_t text_at = std::string::npos;
            auto end_text = [&](std::size_t end)
            {
                if (text_at == std::string::npos)
                    return true;
                const std::string text = trim(body.substr(text_at, end - text_at));
                text_at = std::string::npos;
                for (const char ch : text)
                {
                    if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f)
                    {
                        c.error = "text between keys must be one line: send Enter as \\return and Tab as \\tab.";
                        return false;
                    }
                }
                if (!text.empty())
                    c.presses.push_back({text, ""});
                return true;
            };
            bool after_key = false;
            for (std::size_t i = 0; i < body.size();)
            {
                const char ch = body[i];
                if (ch == '\\' || (ch == '/' && (i == 0 || after_key || is_space(body[i - 1]))))
                {
                    KeyToken t = key_token(body, i);
                    if (t.scan == KeyToken::NotKey && i == 0)
                        return std::nullopt;
                    if (t.scan == KeyToken::Bad)
                    {
                        c.error = t.error;
                        return c;
                    }
                    if (t.scan == KeyToken::Key)
                    {
                        if (!end_text(i))
                            return c;
                        c.presses.push_back(t.press);
                        i = t.end;
                        after_key = true;
                        continue;
                    }
                }
                if (text_at == std::string::npos)
                    text_at = i;
                after_key = false;
                ++i;
            }
            if (!end_text(body.size()))
                return c;
            // "/esc r-ABC123", "\ctrl x \ctrl s r-ABC123": the run, not text.
            if (c.presses.size() > 1 && c.presses.back().name.empty() &&
                c.presses.back().bytes.find(' ') == std::string::npos && looks_like_handle(c.presses.back().bytes))
            {
                c.handle = c.presses.back().bytes;
                c.presses.pop_back();
            }
            c.kind = CommandKind::Control;
            for (const auto &p : c.presses)
                c.text += p.bytes;
            return c;
        }
    } // namespace

    Command parse_command(const std::string &raw)
    {
        Command c;
        const std::string body = trim(raw);
        if (body.empty())
        {
            c.error = "empty message";
            return c;
        }
        if (starts_with(body, "//"))
        {
            // Name-clash escape: "//cmd" is the child's "/cmd".
            c.kind = CommandKind::ChildCommand;
            c.text = body.substr(1);
            return c;
        }
        // Keys — always for the terminal, never the child's "/esc" command.
        if (auto keys = parse_keys(body))
            return *keys;
        if (body[0] != '/')
        {
            c.kind = CommandKind::Prompt;
            c.text = body;
            return c;
        }

        // Our command names and options match in any case ("/Ctrl C",
        // "--Select"); anything passed on to the child stays verbatim.
        std::string name, rest;
        split_head(body, name, rest);
        name = lower(name);

        if (name == "answer")
        {
            c.kind = CommandKind::Answer;
            const auto tok = tokenize(rest);
            if (tok.empty())
            {
                c.kind = CommandKind::Invalid;
                c.error = "usage: /answer <request-id> [--select N] [--text \"...\"] [--field key=value]. "
                          "Use the request ID and answer format shown on the question card.";
                return c;
            }
            c.handle = tok[0];
            for (std::size_t i = 1; i < tok.size(); ++i)
            {
                const std::string opt = lower(option_dashes(tok[i]));
                if ((opt == "--select" || opt == "--text" || opt == "--field") && i + 1 == tok.size())
                {
                    c.kind = CommandKind::Invalid;
                    c.error = opt + " requires a value. Use the answer format shown on the question card.";
                    return c;
                }
                if (opt == "--select" && i + 1 < tok.size())
                    c.selects.push_back(tok[++i]);
                else if (opt == "--text" && i + 1 < tok.size())
                    c.answer_text = tok[++i];
                else if (opt == "--field" && i + 1 < tok.size())
                {
                    const std::string kv = tok[++i];
                    const auto eq = kv.find('=');
                    if (eq == std::string::npos || eq == 0)
                    {
                        c.kind = CommandKind::Invalid;
                        c.error = "--field needs key=value (got '" + kv + "')";
                        return c;
                    }
                    c.fields.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
                }
                else if (starts_with(opt, "--"))
                {
                    c.kind = CommandKind::Invalid;
                    c.error = "unknown /answer option '" + tok[i] + "'. Use --select, --text or --field.";
                    return c;
                }
                else
                    c.selects.push_back(tok[i]); // "/answer id 2" shorthand
            }
            return c;
        }
        if (name == "input" || name == "keys")
        {
            c.kind = name == "input" ? CommandKind::Input : CommandKind::Keys;
            handle_and_text(rest, c.handle, c.text);
            if (c.handle.empty() || c.text.empty())
            {
                c.kind = CommandKind::Invalid;
                c.error = "usage: /" + name + " <run-handle> " +
                          (name == "input" ? "--text \"...\"" : "<keys, e.g. ^C or <enter>>");
            }
            return c;
        }
        if (name == "stop" || name == "kill")
        {
            c.kind = name == "stop" ? CommandKind::Stop : CommandKind::Kill;
            c.handle = trim(rest);
            if (!c.handle.empty() && !looks_like_handle(c.handle))
            {
                // "/stop now please" is not ours — it is the child's command.
                c.kind = CommandKind::ChildCommand;
                c.text = body;
                c.handle.clear();
            }
            return c;
        }
        if (name == "resume" && rest.empty())
        {
            c.kind = CommandKind::Resume;
            return c;
        }
        if (name == "screen" && (rest.empty() || lower(rest) == "show" || lower(rest) == "hide"))
        {
            c.kind = CommandKind::Screen;
            c.text = lower(rest); // "" = toggle
            return c;
        }
        if (name == "get")
        {
            c.kind = CommandKind::Get;
            c.text = strip_outer_quotes(rest);
            if (c.text.empty())
            {
                c.kind = CommandKind::Invalid;
                c.error = "usage: /get <file>. A relative path starts in the program's current directory.";
            }
            return c;
        }
        if (name == "put")
        {
            c.kind = CommandKind::Put;
            c.text = strip_outer_quotes(rest);
            return c;
        }
        if ((name == "status" || name == "help") && rest.empty())
        {
            c.kind = name == "status" ? CommandKind::Status : CommandKind::Help;
            return c;
        }
        // Anything else is the agent's own command, verbatim.
        c.kind = CommandKind::ChildCommand;
        c.text = body;
        return c;
    }

    PromptWrite frame_prompt(const std::string &text, const std::string &submit, bool bracketed_paste,
                             bool paste)
    {
        PromptWrite w;
        w.submit = submit;
        if (bracketed_paste && (paste || text.find('\n') != std::string::npos))
            w.text = "\x1b[200~" + text + "\x1b[201~";
        else
            w.text = text;
        return w;
    }

    bool is_mutating(CommandKind k)
    {
        switch (k)
        {
        case CommandKind::Screen:
        case CommandKind::Status:
        case CommandKind::Help:
        case CommandKind::Invalid:
            return false;
        default:
            return true;
        }
    }

    const char *command_name(CommandKind k)
    {
        switch (k)
        {
        case CommandKind::Prompt:
            return "prompt";
        case CommandKind::ChildCommand:
            return "command";
        case CommandKind::Answer:
            return "answer";
        case CommandKind::Input:
            return "input";
        case CommandKind::Keys:
            return "keys";
        case CommandKind::Control:
            return "control";
        case CommandKind::Stop:
            return "stop";
        case CommandKind::Kill:
            return "kill";
        case CommandKind::Resume:
            return "resume";
        case CommandKind::Screen:
            return "screen";
        case CommandKind::Get:
            return "get";
        case CommandKind::Put:
            return "put";
        case CommandKind::Status:
            return "status";
        case CommandKind::Help:
            return "help";
        case CommandKind::Invalid:
            return "invalid";
        }
        return "?";
    }

} // namespace yrun
