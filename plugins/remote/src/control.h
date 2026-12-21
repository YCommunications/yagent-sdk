// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// The phone's control surface, as y-run reads it.
//
// The daemon routes "/<agent> rest" to this wrapper with command_name =
// <agent> and command_args = rest, and everything else it routes here (plain
// text to the selected agent, an otherwise-unhandled "/cmd") verbatim. This
// module turns that body into a Command; enforcement (modes, run context,
// arbitration) is the wrapper's job. Command names, options, run handles and
// request ids match in any case ("/Ctrl C" is "/ctrl c"); text, keys typed
// with /keys and the child's own commands keep theirs.
//
//   plain text                       → Prompt
//   /name args                       → ChildCommand "/name args" (verbatim)
//   //name args                      → ChildCommand "/name args" (name-clash escape)
//   /answer <ask> --select N [--select M | --select N,M] [--text "..."]
//          [--field key=value ...]
//   /answer <ask> <N|key>            → Answer
//   /input <run> [--text] <text>     → Input (explicit run context, legacy apps)
//   /keys <run> <keys>               → Keys (caret/named keys, keys mode only)
//   /esc  /return (/enter)  /tab     → Control: a message that starts with a
//   /up  /down  /left  /right          key is keys and the text between them,
//   /ctrl K  /alt K  /shift K          each written \key or /key in any case,
//   /cmd K (sent as Alt)               anything between a modifier and its key
//   ... [<run>]                        ("\ctrl+x", "/ctrl X", "\alt-enter"):
//                                      "\esc :q! \return" is Esc, ":q!",
//                                      Return. K: a letter (/ctrl also
//                                      @ [ \ ] ^ _ ?, "^C"), a character
//                                      (/alt), or tab enter esc space
//                                      backspace up down left right
//   /stop [<run>]                    → Stop (the profile's interrupt)
//   /kill [<run>]                    → Kill (process group; needs --allow-kill)
//   /resume                          → Resume (clear a paused stream)
//   /screen [show|hide]              → Screen (this phone's live screen; bare
//                                      toggles)
//   /get <path>                      → Get (a file for the phone; profiles
//                                      with multimedia.write)
//   /put [<name>]                    → Put (with an attachment: save it under
//                                      <name>; any message with an attachment
//                                      is a put, so the command is optional)
//   /status  /help                   → read-only
#pragma once

#include <string>
#include <vector>

namespace yrun
{
    enum class CommandKind
    {
        Prompt,
        ChildCommand,
        Answer,
        Input,
        Keys,
        Control, // keys and text (/esc, /ctrl X, "\esc :q! \return"): prompt mode, unlike /keys
        Stop,
        Kill,
        Resume,
        Screen,
        Get,
        Put,
        Status,
        Help,
        Invalid,
    };

    // One key of a Control message, or the text between two keys: the
    // program reads each on its own.
    struct KeyPress
    {
        std::string bytes; // what the program reads
        std::string name;  // "Esc", "^C", "Shift+Tab"; empty for text
    };

    struct Command
    {
        CommandKind kind = CommandKind::Invalid;
        std::string text;                                        // Prompt / ChildCommand / Input / Keys / Control payload
                                                                 // (Control: all its presses' bytes);
                                                                 // Screen: "show", "hide" or "" (toggle);
                                                                 // Get: the path; Put: the file name or ""
        std::vector<KeyPress> presses;                           // Control, in order
        std::string handle;                                      // run handle (Input/Keys/Control/Stop/Kill) or ask id (Answer)
        std::vector<std::string> selects;                        // Answer
        std::string answer_text;                                 // Answer --text
        std::vector<std::pair<std::string, std::string>> fields; // Answer --field key=value
        std::string error;                                       // Invalid: why
    };

    Command parse_command(const std::string &body);

    // How a prompt is typed into the program: the text, then the submit key
    // (a separate write when the profile asks for a pause between them). A
    // multi-line prompt goes in as ONE bracketed paste when the program has
    // turned that on (CSI ?2004h), so it receives one prompt — not a submit
    // per line. Otherwise the text is typed as it is. `paste`: one line is
    // pasted too (a profile's input.paste).
    struct PromptWrite
    {
        std::string text;
        std::string submit;
    };
    PromptWrite frame_prompt(const std::string &text, const std::string &submit, bool bracketed_paste,
                             bool paste = false);

    // True for kinds that change the child or answer it. Read-only commands
    // (screen, status, help) need no run context — /screen changes only what
    // this phone is shown.
    bool is_mutating(CommandKind k);

    const char *command_name(CommandKind k);

} // namespace yrun
