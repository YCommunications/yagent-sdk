// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// The y-run wrapper loop.
//
// One process per agent. It owns the child on a PTY (unless --no-child), the
// stream/1 connection to yagentd, the ask/1 socket, and every remote-control
// decision: modes, run handles and staleness, input arbitration, asks and
// their single claim arbiter, output rendering and limits, and the audit
// trail. yagentd stays a transport — it never sees what these mean.
#pragma once

#include <string>
#include <vector>

namespace yrun
{
    enum class Mode
    {
        Mirror,  // view output and snapshots
        Approve, // + answer asks, /stop
        Prompt,  // + prompts and commands; /kill with --allow-kill
        Keys,    // + raw keys; /kill with --allow-kill
    };

    bool parse_mode(const std::string &s, Mode &out);
    const char *mode_name(Mode m);

    struct RunOptions
    {
        std::string name; // agent name; plugin id is "agent.<name>"
        std::vector<std::string> sessions;
        Mode mode = Mode::Prompt;
        bool allow_kill = false;
        // Require a reply to this run's messages (or the explicit run handle)
        // for every input. Off by
        // default: plain text from a phone that has already been shown this
        // run, written after it started, counts as context too.
        bool strict_context = false;
        std::string profile = "generic";
        std::string render; // "" = the profile's; else auto | line | screen
        bool headless = false;
        bool no_child = false;
        int cols = 0;
        int rows = 0;
        std::string plugin_socket;
        std::string token;
        std::string launcher_version;
        std::vector<std::string> redact;
        // Limit overrides (0 = keep the profile's).
        std::size_t message_bytes = 0;
        std::size_t prompt_budget_bytes = 0;
        int messages_per_minute = 0;
        std::vector<std::string> command;
        // One-off mode (`yagent ask/notify --agent NAME` when no wrapper named
        // NAME is running): serve exactly this ask/1 request with no child and
        // no socket, print its result on stdout and exit with the ask
        // contract's code.
        std::string once_request;
        // The caller holds standard input open while it wants the answer: its
        // end withdraws the question.
        bool once_until_eof = false;
    };

    // Runs until the child exits (returning its exit code) or, with
    // --no-child, until SIGINT/SIGTERM (returning 0). Setup failures return
    // 3 (no granted session), 5 (daemon unavailable/incompatible/lease held)
    // or 64 (bad options), after printing why on stderr. A one-off run
    // returns the ask/notify exit code of its single request.
    int run_wrapper(const RunOptions &opts);

} // namespace yrun
