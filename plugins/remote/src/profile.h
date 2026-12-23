// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-run profiles — schema
// y-run-profile/1, documented in profiles/README.md.
#pragma once

#include "json.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace yrun
{
    struct OutputLimits
    {
        // Every phone message — output, snapshots, answers — is at most this
        // big. An answer longer than that is split into numbered parts; an
        // output message instead leaves out its middle (see message_lines).
        std::size_t message_bytes = 65536;
        // Line-mode output: one message per burst of output, sent once the
        // program has been quiet this long (the quiet gap: a shorter pause
        // is part of the same output) or its shell prompt is back...
        int idle_flush_ms = 3000;
        // ...or once it has been printing this long without such a pause.
        int batch_max_ms = 5000;
        // An output message longer than this many lines (or message_bytes)
        // keeps its first and last lines with one "… N lines omitted …"
        // line between them.
        int message_lines = 500;
        // Terminal output per prompt: what the program prints after a new prompt (text
        // or an answer from the phone, /stop, Enter on the computer), and a
        // program's terminal answer to it. Hook answers have their own limit.
        // Past it the middle is elided. A new
        // prompt starts again from zero; the session as a whole is unlimited.
        std::size_t prompt_budget_bytes = 512 * 1024;
        // Output messages per minute: more waits for the next minute (it is
        // never dropped). Asks never count.
        int messages_per_minute = 30;
        int screen_lines = 40; // rows in /screen and snapshots
        // Screen snapshots (full-screen and redrawing programs): at most one
        // update of the live snapshot message per interval.
        int snapshot_interval_ms = 3000;
    };

    // Guessed question cards.
    // Each detector is on only when its section is present in the profile.
    struct YesNoRule
    {
        bool enabled = false;
        // ECMAScript regexes tested against the row the cursor waits on.
        std::vector<std::string> patterns;
        std::string yes = "y"; // keys typed for each answer; Enter follows
        std::string no = "n";  // when the terminal reads whole lines
        // Every "(X)word" in the matched row is an option, answered by its
        // letter: "(Y)es/(N)o/(D)on't ask again" (aider). Off: Yes and No.
        bool letters = false;
        // Enter after the answer: "auto" when the terminal reads whole lines,
        // "always" for a line editor that reads single keys (prompt_toolkit).
        bool enter_always = false;
    };

    struct MenuRule
    {
        bool enabled = false;
        // A numbered menu ("❯ 1. Yes / 2. No") under a question row that
        // matches `question`. The selected row carries one of `cursor`.
        std::string question = "\\?\\s*$";
        std::vector<std::string> cursor = {"\xE2\x9D\xAF", ">"}; // ❯ >
        // The marks of the other rows. Set, the menu has no numbers: each
        // row is a mark and a label ("● Allow" / "○ Deny": goose), answered
        // with "arrows".
        std::vector<std::string> unselected;
        // What answering option N types: "{n}" (its number), any key spec
        // around it ("{n}\\r"), or "arrows" (move the cursor, then Enter).
        std::string answer = "{n}";
        int context_rows = 8; // rows above the question shown on the card
        // The program's own input row ("❯ "). Drawn below a menu, it means
        // the menu is part of the conversation (an answer quoting a
        // dialog): the program waits for text, not a choice.
        std::string input_row;
        // The option that takes typed text ("Type something."): while it is
        // selected, phone text is typed into it instead of refused.
        std::string text_option;
        // Checkbox menus (several options at once), numbered only: a label
        // starting with `checkbox_off` / `checkbox_on`. `toggle` flips the
        // selected one; the unnumbered row reading one of `submit` sends them
        // (Claude: "Submit", or "Next" on a page before its last).
        std::string checkbox_off, checkbox_on;
        std::vector<std::string> submit;
        std::string toggle = "\r";
    };

    // A dialog's row of buttons ("Allow   Allow for Session   Deny"), side
    // by side under a question. Only the label sets the profile lists are
    // buttons; the selected one is told by its background (screen colours).
    struct ButtonsRule
    {
        bool enabled = false;
        std::vector<std::vector<std::string>> sets; // labels, left to right
        // A button's own key (crush: "a" Allow). A set whose every label has
        // one is answered with it; otherwise the selection is moved with the
        // arrow keys to the chosen button, then Enter — which needs the
        // selected button to be told apart on the screen.
        std::vector<std::pair<std::string, std::string>> keys; // label → decoded keys
        // The dialog's question: the nearest row above the buttons that
        // matches (within the dialog box, when they are in one; otherwise
        // within context_rows).
        std::string question = "\\?\\s*$";
        int context_rows = 8; // rows of the dialog shown on the card
    };

    // Rows that ask for typed text, by pattern. Matched on the row the
    // cursor waits on, case ignored.
    struct RowRule
    {
        bool enabled = false;
        std::vector<std::string> patterns;
    };

    struct AskRules
    {
        int idle_ms = 1500; // the prompt must sit unchanged this long
        // Hidden input (a password): a text card whose answer is typed although
        // the terminal does not echo it, and is never shown again. Reading a
        // line with echo off is asking for one, whatever the row says. While
        // single keys are read, only a row matching a pattern is
        // (HiddenInput::Keys).
        RowRule secret;
        RowRule text; // a visible field ("Enter your name:"): a text card
        YesNoRule yes_no;
        MenuRule menu;
        ButtonsRule buttons;
        // Names of screen parsers (src/parsers/) to try, in order; the first
        // prompt one of them recognises wins. parser_list is set when the
        // profile has an `asks.parsers` array, including an empty one (then
        // nothing is guessed). Unset: menu, then buttons, then yes/no, each
        // only when that section is enabled.
        bool parser_list = false;
        std::vector<std::string> parsers;
        bool any() const
        {
            if (secret.enabled || text.enabled)
                return true;
            if (parser_list)
                return !parsers.empty();
            return yes_no.enabled || menu.enabled || buttons.enabled;
        }
    };

    // Arguments y-run adds when it starts the program the profile is for —
    // how a profile wires in the program's own hooks, so each final answer
    // comes from the program itself through `y-run hook` (Claude Code:
    // `--settings` with Stop hooks). Applied only when the command's program
    // name is `program`; inserted right after it. "{y-run}" in an argument
    // becomes the path of this y-run, for programs that run a hook without a
    // shell; "{y-run:json}" includes quotes and escapes for an embedded
    // string literal. Hooks run through a shell can use "$YRUN_BIN" instead.
    //
    // A program that takes its hooks from a file or the environment (a
    // settings file named by a variable, an extension file given by path)
    // gets `files` — written by y-run when it starts the program, in a
    // private directory removed when the run ends — and `env`. "{file:KEY}"
    // in an argument, a variable or a file becomes that file's path.
    // "{launch-dir}" names the private directory containing those files.
    struct LaunchArg
    {
        std::string text;  // a JSON object or array in the profile: its compact text
        bool json = false; // ...and then "{y-run}" is substituted JSON-escaped
    };
    struct LaunchFile
    {
        std::string key;  // what "{file:KEY}" names
        std::string name; // file name in the run's directory, or "DIR/FILE"
        LaunchArg content;
    };
    struct LaunchRule
    {
        std::string program;
        std::vector<LaunchArg> args;
        std::vector<std::pair<std::string, LaunchArg>> env;
        std::vector<LaunchFile> files;
        // The rule wires in the program's own final answers (`y-run hook`),
        // so the screen fallback is off. false: arguments only (aider's
        // plain output).
        bool hook = true;
    };

    // The arguments to insert, with "{y-run}" replaced by `self` and
    // "{file:KEY}" by `files`' paths (KEY → path).
    std::vector<std::string> launch_args(const LaunchRule &rule, const std::string &self,
                                         const std::vector<std::pair<std::string, std::string>> &files = {});
    // Return the argv index of the matched program for direct execution and
    // common wrappers (env, npx, and python -m).
    std::optional<std::size_t> launch_program_index(const LaunchRule &rule,
                                                    const std::vector<std::string> &argv);
    // One launch value (an argument, a variable, a file's content) with the
    // same substitutions. `files`: KEY → path. A first entry with an empty key
    // is the directory itself, else it is taken from the first path.
    std::string launch_text(const LaunchArg &arg, const std::string &self,
                            const std::vector<std::pair<std::string, std::string>> &files);

    // The fallback when the program has no such hook: what a phone with the
    // live screen hidden gets instead of it — once the program settles after
    // input, the part of the screen that answers that input, as a chat
    // message. Once per input.
    struct ResultRule
    {
        int idle_ms = 2000; // the screen must sit unchanged this long
        // ECMAScript regex for the program's input row, tested on tidied
        // rows (box sides stripped). Its last match is the input box (that
        // row, the rules right above it and everything below are left out);
        // the match above that is the prompt being answered, and the result
        // starts after it. Empty = the whole screen is the result.
        std::string input_row;
        // ECMAScript regex for a prompt as the program shows it once sent,
        // when that differs from the input row (crush: the user's message,
        // flush left). Set: input_row closes the answer and must follow the
        // latest echo before a result is sent. Empty = input_row.
        std::string echo_row;
        // The program shows a panel beside its conversation (crush's sidebar,
        // on wide terminals): the answer leaves it out.
        bool side_panel = false;
    };

    // Files to and from the phone. `read`: the program reads files the phone
    // sends — any phone message with an attachment is a /put: the file is
    // saved in `dir`, then `prompt` is typed. `write`: the phone may fetch the
    // program's files with /get PATH. Both off unless the profile says so.
    struct MultimediaRule
    {
        bool read = false;
        bool write = false;
        // Where /put saves: "cwd" (the program's current directory), "tmp"
        // (/tmp/y-run-files-<uid>, private), or a directory ("~/..." allowed).
        std::string dir = "cwd";
        // Typed after a /put, with {files} (the saved paths) and {text} (the
        // message's text). Empty: nothing is typed and the text is not used —
        // a shell only stores the file.
        std::string prompt;
        // How {files} quotes a path that needs it: "shell" (single quotes,
        // literal shell arguments) or "double" (double quotes, nothing
        // escaped: aider splits its commands' arguments that way).
        std::string quote = "shell";
    };

    // Cleanup of line replies only. Screen snapshots and completion-hook
    // answers retain their own formatting. Prompt patterns match a complete
    // unfinished terminal line, after terminal escapes have been removed.
    struct LineOutputRule
    {
        bool strip_input_echo = false;
        std::vector<std::string> prompt_patterns;
        // A recognised idle prompt goes out as the last line of the reply
        // (the shell's user and folder) instead of being left out.
        bool show_prompt = false;
        // Show a recognised prompt only when submitted input produced no output.
        bool show_prompt_if_empty = false;
        // ...and is published as the run status's `prompt`, for the apps'
        // status bar.
        bool prompt_in_status = false;
    };

    struct Profile
    {
        std::string name;
        std::string version;
        std::string description;
        std::vector<std::string> tested_agents;
        std::vector<std::string> os;
        std::string render = "line";
        // Whether the phone starts out seeing the live screen (the snapshot
        // message kept up to date while the screen is shown as snapshots).
        // Off for TUIs whose cards and notices say enough (Claude Code); each
        // phone turns it on or off with /screen [show|hide].
        bool live_screen = true;
        // Decoded keys /stop writes, one press at a time (a short pause
        // between them): a TUI that wants Esc twice to stop (crush, opencode).
        std::vector<std::string> interrupt = {"\x03"};
        std::string submit = "\r";
        // Pause between typing a prompt and its submit key — TUIs that take a
        // burst of text plus Enter as a paste need the Enter on its own.
        int submit_delay_ms = 0;
        // How the program takes input, and so how the phone's input bar looks:
        //   "line"   one line per message, Return sends (shells, CLIs);
        //            newlines are refused;
        //   "prompt" multi-line prompts (Claude): a message with newlines is
        //            typed as ONE prompt (a bracketed paste when the program
        //            has turned that on), then the submit key.
        std::string input_mode = "line";
        // Turn phone "smart punctuation" (curly quotes, em dashes) back into
        // ASCII before typing a prompt — what a shell or REPL expects.
        bool ascii_punctuation = false;
        // Every message goes in as a bracketed paste, not only one of several
        // lines. Codex takes fast typing for a paste, and the Enter after it
        // for a line break in it: longer messages were never submitted.
        bool paste = false;
        // Windows only: programs trusted to read raw console input without
        // VT input mode (`input.raw_console_programs`). The password guard
        // takes "echo off, no VT input" as hidden input; while the console's
        // front process is one of these, it does not. Empty: no exception.
        std::vector<std::string> raw_console_programs;
        bool prompt_notice = false;
        int prompt_idle_ms = 2000;
        std::vector<std::string> prompt_patterns;
        AskRules asks;
        LaunchRule launch;
        ResultRule result;
        LineOutputRule line_output;
        MultimediaRule multimedia;
        std::vector<std::string> redact;
        OutputLimits limits;
        std::string source; // file path, or "built-in"
    };

    // Parse a profile document. On failure returns nullopt with *err set.
    std::optional<Profile> parse_profile(const json::Value &doc,
                                         const std::string &source,
                                         std::string *err);

    // Resolve `name_or_path`: an explicit path (contains '/' or ends in .json),
    // else <config>/profiles/<name>.json (local overrides), else the package's
    // plugins/remote/profiles/<name>.json, else the built-in.
    // `searched` (if non-null) receives every location tried, in order.
    std::optional<Profile> load_profile(const std::string &name_or_path,
                                        std::string *err,
                                        std::vector<std::string> *searched = nullptr);

    // Names of the profiles compiled into this binary.
    std::vector<std::string> builtin_profile_names();

    // The built-in profile for a command (program and arguments) when
    // --profile is not given: "shell" for an interactive POSIX shell,
    // "powershell" / "cmd" for those, a coding agent's own profile (claude,
    // aider, ...), else "generic". A shell given a command (-c, /c, -Command)
    // or a script runs a program, not a prompt: "generic". Only a profile
    // whose "os" list names this OS is chosen.
    std::string profile_for_command(const std::vector<std::string> &command);

    // Whether `command` starts a shell to type into: a shell program with
    // options only, none that runs a command (-c, /c, -Command, -File).
    bool is_interactive_shell(const std::vector<std::string> &command);

    // "^C" → "\x03", "\\u001b[A" → ESC [ A, "\\r" → CR. Used for profile keys
    // and for `/keys` from the phone.
    std::optional<std::string> decode_keys(const std::string &spec);

} // namespace yrun
