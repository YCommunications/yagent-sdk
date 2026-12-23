// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-run — the Y Remote wrapper.
//
// Normally started by the yagent launchers, which resolve this binary and
// exec it:
//
//   yagent run --name N --sessions ID ... [-- CMD ARGS]   →  y-run run --token-fd F ...
//   yagent ask QUESTION ...                                →  y-run ask ...
//   yagent notify TEXT ...                                 →  y-run notify ...
//   yagent mcp ...                                         →  y-run mcp ...
//
// It is shipped as source so it can be edited and rebuilt against the
// unchanged binary yagentd and yagent; see README.md.
#include "ask_socket.h"
#include "asks.h"
#include "detect.h"
#include "json.h"
#include "mcp.h"
#include "output.h"
#include "profile.h"
#include "screen.h"
#include "common.h"
#include "platform/platform.h"
#include "wrapper.h"

#include "agent/plugin_util.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <thread>
#include <string>
#include <vector>

namespace
{
    using yrun::kExitUnavailable;
    using yrun::kExitUsage;

    void print_run_help()
    {
        std::cout << R"(yagent run - control a terminal program from Y Communicator

Usage:
  yagent run [--name NAME] [--sessions ID[,ID...]] [options] -- COMMAND [ARGS...]
  yagent run --name NAME [--sessions ID[,ID...]] --no-child [options]

Start here:
  1. Start a program, for example your shell:
       yagent run -- zsh
  2. In the phone's chat, send `pwd`, or `/shell pwd` when other agents share
     it. Use `/shell /help` for commands.

Agent and sessions:
  --name NAME                 Name used on the phone as /NAME. Default: shell
                              for a shell you type into, else the program's
                              name.
  --sessions IDS              Comma-separated session IDs or unique prefixes
                              (`yagent session list`). Only these sessions
                              receive output. Optional for a single active
                              paired phone registered for mobile push.

Remote access:
  --mode MODE                 Set the phone's permissions (default: prompt).
    mirror                    View output and screen snapshots.
    approve                   Also answer questions and interrupt the program.
    prompt                    Also send text, commands, Esc and Ctrl keys.
    keys                      Also send raw key sequences with /keys.
  --allow-kill                Allow /kill in prompt or keys mode. It terminates
                              the program and its process group.
  --strict-context            Require input to reply to a message from this run
                              or include its run ID. Normally, new messages
                              are accepted once the phone has seen the run.

Program and display:
  --profile NAME|PATH         Built-in: generic, shell, claude, codex, copilot, agy,
                              aider, goose, crush, opencode, qwen, pi;
                              cmd and powershell
                              on Windows. Also accepts a profile JSON file.
                              Default: the one for the program (shell for
                              bash, zsh, fish... started without a command or
                              script; claude for claude), else generic.
  --render MODE               Override the profile's output style:
    auto                      Lines; screen snapshots for programs that redraw.
    line                      Lines; snapshots for full-screen programs.
    screen                    Screen snapshots, updated in place.
  --no-child                  Serve ask/notify requests without a program.
  --headless                  Run without local terminal input or output.
  --cols N                    Terminal width, 10-1000 (headless default: 120).
  --rows N                    Terminal height, 10-1000 (headless default: 40).

Output limits (override the profile; N must be a positive integer):
  --max-message-bytes N       Maximum bytes per phone message (minimum: 256;
                              default 10240).
  --prompt-budget-bytes N     Terminal-output budget per prompt; each prompt starts
                              again (default 524288). The session is unlimited.
  --messages-per-minute N     Output messages per minute; more waits, never
                              dropped.
  --redact REGEX              Replace matches with [redacted]. Repeatable.

Examples (add --sessions ID if the phone is not selected automatically):
  yagent run -- claude
  yagent run -- codex
  yagent run -- copilot
  yagent run --name build --mode mirror -- make
  yagent run --name ops --no-child

In prompt and keys modes, a shell or an agent with shell access can execute
commands as your local user. The phone cannot change the mode.

Use `yagent run` to set up authentication and connect to the daemon.
For direct y-run development: --token-file PATH or --token-fd FD supplies the
agent token; --plugin-socket PATH selects the daemon's plugin socket.
Use `y-run check-profile NAME` to inspect profile settings and limits.

Exit status: the program's exit code, or 0 when a --no-child run is stopped.
Setup errors: 3 no permitted session, 5 unavailable, 64 invalid arguments.
)";
    }

    void print_help(std::ostream &out = std::cout)
    {
        out << "y-run " << yrun::kVersion << R"( - remote terminal control for Y Communicator

Run a local CLI agent, shell or other terminal program and use it from your
paired phone. Scripts can also send questions and notifications to the phone.

Everyday commands (use the yagent launcher):
  yagent run ...                   Start a remotely controlled program.
  yagent ask "QUESTION" ...        Ask a question and wait for an answer.
  yagent notify "TEXT" ...         Send a notification to the phone.
  yagent mcp ...                   MCP server: any MCP client can do both.

Quick start:
  yagent run -- zsh                (or bash, powershell, claude, ...)
  On the phone, send `pwd`. If the phone isn't selected automatically, add
  --sessions ID (`yagent session list`).

Help for each command:
  yagent run --help                Setup, permissions, profiles and limits.
  yagent ask --help                Questions, typed fields and JSON results.
  yagent notify --help             Notification delivery and priority.
  yagent mcp --help                Client setup and tools.

Profile and integration tools:
  y-run check-profile NAME|PATH    Validate a profile and show its settings.
  y-run replay [options] FILE      Preview a recorded terminal session.
  y-run hook [options] [JSON]      Send a program's final answer to the phone.

Use `y-run COMMAND --help` or `y-run help COMMAND` for command details.
The run, ask, notify and mcp commands are also available directly through y-run;
`yagent run` handles agent registration and authentication for you.

Other options:
  y-run --help
  y-run --version
)";
    }

    void print_ask_help()
    {
        std::cout << R"(yagent ask - ask a question on the phone and wait for an answer

Usage:
  yagent ask [options] "QUESTION"

Choose an agent:
  --agent NAME                Use this running agent. Inside a wrapped program,
                              the default is its parent agent ($YRUN_SOCKET).
  --sessions IDS              Session IDs or unique prefixes for a one-off ask.
                              Requires --agent NAME. If NAME is not running,
                              start it for this request, then exit. Sessions
                              may also be inherited from the parent agent.
                              A running agent keeps its existing sessions.
  --one-off                   Always ask once as --agent NAME on --sessions IDS,
                              through the daemon yagent targets; never hand the
                              question to a running agent of that name. Refused
                              while NAME runs on that daemon.

Question and answer:
  --kind KIND                 approval (default), choice, text or form.
    approval                  Approve / Deny, unless --option replaces them.
    choice                    Choose from the supplied options.
    text                      Enter a free-text answer.
    form                      Fill in fields without choosing an option.
  --option KEY=LABEL          Add an option. Repeat for each choice. The key
                              "other" is reserved for --other.
  --multi                     Allow more than one selected option.
  --other                     Allow a free-text "Other" answer.
  --field SPEC                Add a typed field (see below). Repeatable.
  --timeout SECONDS           Wait 5-7200 seconds (default: 7200, 2 hours).
                              A newer message from the agent dismisses it sooner.
  --priority LEVEL            high, normal (default) or low. Low sends no push.
  --subject ID                What the question is about (1-64 bytes), such as
                              a user or ticket id. A newer ask with the same
                              agent and subject replaces this one: its card
                              goes away and this command exits 4 (cancelled).
  --json                      Compatibility flag; results are always JSON.
  --                          End options; the next argument is the question.

Typed fields:
  --field KEY[:TYPE][=DEFAULT]
  Types: string (default), integer, number, boolean, or choices such as a|b|c.
  Fields are required unless KEY ends in ? or a default is supplied.
  Choosing Deny skips required fields. Quote specs that contain | or ?.

Advanced schema:
  --options-json JSON         An options array, or an object with options,
                              fields, multi and other. For example:
    '[{"key":"yes","label":"Yes"},{"key":"no","label":"No"}]'
    '{"fields":[{"key":"replicas","type":"integer","min":1,"max":10}]}'

Examples (inside a wrapped program, or add --agent NAME):
  yagent ask "Deploy to staging?"
  yagent ask "Database?" --kind choice --option pg=Postgres --option db=SQLite
  yagent ask "Release?" --field version --field replicas:integer=3
  yagent ask "Environment?" --kind form --field 'env:staging|prod'
  yagent ask "Notes?" --kind text --timeout 600

Result:
  Stdout contains one JSON object. The first valid answer from any phone wins.
  Exit 0 means answered, including Deny. Read "selected" to decide what to do.
  Key result fields: {"status":"answered","selected":["approve"]}

Exit codes:
   0  Answered, including Deny.
   2  Timed out.
   3  No permitted session.
   4  Cancelled: the agent stopped, or a newer ask with the same --subject
      replaced this one.
   5  Agent unavailable or incompatible.
  64  Invalid arguments.
)";
    }

    void print_notify_help()
    {
        std::cout << R"(yagent notify - send a notification to the phone

Usage:
  yagent notify [options] "TEXT"

Options:
  --agent NAME                Use this running agent. Inside a wrapped program,
                              the default is its parent agent ($YRUN_SOCKET).
  --sessions IDS              Session IDs or unique prefixes for a one-off send.
                              Requires --agent NAME. If NAME is not running,
                              start it for this request, then exit. Sessions
                              may also be inherited from the parent agent.
                              A running agent keeps its existing sessions.
  --one-off                   Always send once as --agent NAME to --sessions IDS,
                              through the daemon yagent targets; never hand the
                              message to a running agent of that name. Refused
                              while NAME runs on that daemon.
  --priority LEVEL            high, normal (default) or low. Low sends no push.
  --json                      Compatibility flag; results are always JSON.
  --                          End options; the next argument is the message.

Examples:
  yagent notify "Build finished" --agent build
  yagent notify "Backup complete" --agent ops --sessions SESSION --priority low

Result:
  Stdout contains one JSON object. Success has "status":"delivered".
  Waits for delivery, but does not ask the phone user for an answer.
  Exit codes: 0 delivered, 3 no permitted session, 5 unavailable,
              64 invalid arguments.
)";
    }

    void print_mcp_help()
    {
        std::cout << R"(yagent mcp - let an MCP client reach the phone

Usage:
  yagent mcp [options]

An MCP server on standard input and output. The MCP client (Claude Code,
Codex, Cursor, ...) starts it; there is nothing to run by hand. Its tools:
  ask_human                   Ask a question on the phone: approve or deny,
                              choices, text, or typed fields.
  notify_human                Send a message to the phone.

Options:
  --sessions IDS              Session IDs or unique prefixes of the phones to
                              reach. Default: the only paired phone.
  --agent NAME                The name the phone shows (default: mcp). Without
                              --sessions, a running agent of that name is used
                              with its own sessions. While one request is open,
                              others are NAME-2, NAME-3 and so on.
  --wait SECONDS              How long one tool call waits, 5-7200 (default:
                              50). After that ask_human returns "pending" and
                              the client calls it again. Must be less than the
                              client's own tool timeout.

Inside a program started with `yagent run`, requests go through that run
unless --agent or --sessions is given. Once it has ended, they fail.

Set up a client:
  claude mcp add yagent -- yagent mcp --wait 1500
  codex mcp add yagent -- yagent mcp

Only "approved": true in the result is permission. A timeout, a cancelled call
or an error never is. If the client stops, its open questions are withdrawn.

Exit codes: 0 the client closed the connection, 64 invalid arguments.
)";
    }

    void print_hook_help()
    {
        std::cout << R"(y-run hook - forward a program's final answer to its phone

Usage:
  y-run hook --text FIELD [--error FIELD]... [--when FIELD=VALUE]...
             [--skip-prefix FIELD=PREFIX]... [JSON]
  y-run hook --copilot [JSON]
  y-run hook --agy [--error FIELD]... [JSON]
  y-run hook --agy-step [JSON]

Called by a program's completion hook, usually configured by a profile.
Reads a JSON event from the final argument or stdin and sends its answer to
the parent wrapper through $YRUN_SOCKET. Dotted paths can include zero-based
array indexes (input-messages.0).
Use stdin for large events to avoid operating-system argument-size limits.
Answers up to 10 MiB (text and errors combined) are sent in full, split into
the profile's smaller message parts; the terminal-output budget does not apply.

Options:
  --text FIELD                Field containing the final answer.
  --copilot                   Read the completed turn from a GitHub Copilot
                              agentStop event's local session transcript.
  --agy                       Read the completed turn from an Antigravity Stop
                              event's local transcript. Prints {}, which
                              Antigravity expects.
  --agy-step                  Note the step an Antigravity PreInvocation event
                              starts at. --agy sends no answer without it.
  --error FIELD               Error field. Repeat to combine fields.
  --when FIELD=VALUE          Forward matching events. All filters must match.
  --skip-prefix FIELD=PREFIX  Ignore events where this field starts with PREFIX.

Example:
  y-run hook --text message --when type=done '{"type":"done","message":"Ready"}'

Except with --agy, normal operation writes nothing to stdout; diagnostics go to stderr.
Always exits 0 so a reporting failure does not fail the wrapped program.
)";
    }

    void print_replay_help()
    {
        std::cout << R"(y-run replay - preview a recorded terminal session

Usage:
  y-run replay [options] FILE

Read raw terminal output from FILE without starting a program or connecting
to the daemon. Show detected question cards, the keys each answer would send,
the final phone screen, and the fallback answer used when no hook is available.

Options:
  --profile NAME|PATH         Profile name or JSON file (default: generic).
  --cols N                    Recorded terminal width, 10-1000 (default: 120).
  --rows N                    Recorded terminal height, 10-1000 (default: 40).
  --                          End options; the next argument is the file name.

Example:
  y-run replay --profile claude --cols 120 --rows 40 session.raw

Exit codes: 0 complete, 1 profile/file error, 64 invalid arguments.
)";
    }

    void print_profile_help()
    {
        std::cout << R"(y-run check-profile - validate a profile and show its settings

Usage:
  y-run check-profile NAME|PATH

Use a built-in name (generic, shell, claude, codex, copilot, agy, aider, goose,
crush, opencode, qwen, pi; cmd and powershell on Windows) or a profile JSON file.
Print the resolved source, display and input settings, question detection,
hook configuration and output limits. No daemon connection is needed.

Examples:
  y-run check-profile shell
  y-run check-profile ./my-profile.json

Exit codes: 0 valid, 1 profile error, 64 invalid arguments.
)";
    }

    bool print_command_help(const std::string &command)
    {
        if (command == "run")
            print_run_help();
        else if (command == "ask")
            print_ask_help();
        else if (command == "notify")
            print_notify_help();
        else if (command == "mcp")
            print_mcp_help();
        else if (command == "hook")
            print_hook_help();
        else if (command == "replay")
            print_replay_help();
        else if (command == "check-profile")
            print_profile_help();
        else
            return false;
        return true;
    }

    bool is_help(const std::string &arg)
    {
        return arg == "--help" || arg == "-h";
    }

    bool parse_size(const std::string &s, std::size_t &out)
    {
        if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos || s.size() > 12)
            return false;
        const auto value = std::stoull(s);
        if (value > std::numeric_limits<std::size_t>::max())
            return false;
        out = static_cast<std::size_t>(value);
        return true;
    }

    // --token-fd: a descriptor (macOS/Linux) or a handle (Windows), closed
    // once read so the wrapped child never inherits it.
    std::string read_token_fd(int fd)
    {
        return yrun::trim(yrun::os::read_inherited(fd));
    }

    void print_result(const yrun::json::Value &v)
    {
        std::cout << v.dump() << std::endl;
    }

    // The first line of standard input, for a sender that writes only that.
    std::string read_stdin_line()
    {
        std::string line;
        char buf[4096];
        while (line.find('\n') == std::string::npos)
        {
            const std::ptrdiff_t n = yrun::os::read_stdin(buf, sizeof(buf));
            if (n <= 0)
                break;
            line.append(buf, static_cast<std::size_t>(n));
        }
        return line.substr(0, line.find('\n'));
    }

    int fail_json(const char *status, const std::string &error, int code)
    {
        auto v = yrun::json::Value::object();
        v.set("status", status);
        v.set("error", error);
        print_result(v);
        return code;
    }

    int cmd_run(int argc, char **argv)
    {
        yrun::RunOptions o;
        std::string token_file;
        int token_fd = -1;
        std::string sessions;
        bool profile_given = false;
        int i = 0;
        auto need = [&](const char *flag) -> std::string
        {
            if (i + 1 >= argc)
            {
                std::cerr << "y-run run: " << flag << " requires a value. See `yagent run --help`.\n";
                std::exit(kExitUsage);
            }
            return argv[++i];
        };
        for (; i < argc; ++i)
        {
            const std::string a = argv[i];
            if (a == "--")
            {
                for (int j = i + 1; j < argc; ++j)
                    o.command.push_back(argv[j]);
                break;
            }
            if (a == "-h" || a == "--help")
            {
                print_run_help();
                return 0;
            }
            if (a == "--name")
                o.name = need("--name");
            else if (a.rfind("--name=", 0) == 0)
                o.name = a.substr(7);
            else if (a == "--sessions")
                sessions = need("--sessions");
            else if (a.rfind("--sessions=", 0) == 0)
                sessions = a.substr(11);
            else if (a == "--mode")
            {
                if (!yrun::parse_mode(need("--mode"), o.mode))
                {
                    std::cerr << "y-run run: --mode must be mirror, approve, prompt or keys\n";
                    return kExitUsage;
                }
            }
            else if (a == "--allow-kill")
                o.allow_kill = true;
            else if (a == "--strict-context")
                o.strict_context = true;
            else if (a == "--profile")
            {
                o.profile = need("--profile");
                profile_given = true;
            }
            else if (a == "--render")
            {
                o.render = need("--render");
                if (o.render != "auto" && o.render != "line" && o.render != "screen")
                {
                    std::cerr << "y-run run: --render must be auto, line or screen\n";
                    return kExitUsage;
                }
            }
            else if (a == "--no-child")
                o.no_child = true;
            else if (a == "--headless")
                o.headless = true;
            else if (a == "--cols" || a == "--rows")
            {
                std::size_t v = 0;
                if (!parse_size(need(a.c_str()), v) || v < 10 || v > 1000)
                {
                    std::cerr << "y-run run: " << a << " must be an integer from 10 to 1000.\n";
                    return kExitUsage;
                }
                (a == "--cols" ? o.cols : o.rows) = static_cast<int>(v);
            }
            else if (a == "--redact")
                o.redact.push_back(need("--redact"));
            else if (a == "--max-message-bytes" || a == "--prompt-budget-bytes" || a == "--run-budget-bytes" ||
                     a == "--messages-per-minute")
            {
                std::size_t v = 0;
                if (!parse_size(need(a.c_str()), v) || v == 0 ||
                    (a == "--messages-per-minute" && v > std::numeric_limits<int>::max()))
                {
                    std::cerr << "y-run run: " << a << " must be a positive integer";
                    if (a == "--messages-per-minute")
                        std::cerr << " no greater than " << std::numeric_limits<int>::max();
                    std::cerr << ".\n";
                    return kExitUsage;
                }
                if (a == "--max-message-bytes")
                    o.message_bytes = v;
                else if (a == "--prompt-budget-bytes" || a == "--run-budget-bytes") // the old name
                    o.prompt_budget_bytes = v;
                else
                    o.messages_per_minute = static_cast<int>(v);
            }
            else if (a == "--plugin-socket")
                o.plugin_socket = need("--plugin-socket");
            else if (a == "--token-fd")
            {
                std::size_t v = 0;
                if (!parse_size(need("--token-fd"), v) || v > std::numeric_limits<int>::max())
                {
                    std::cerr << "y-run run: --token-fd must be a file descriptor from 0 to "
                              << std::numeric_limits<int>::max() << ".\n";
                    return kExitUsage;
                }
                token_fd = static_cast<int>(v);
            }
            else if (a == "--token-file")
                token_file = need("--token-file");
            else if (a == "--agent-version")
                o.launcher_version = need("--agent-version");
            else if (a == "--once")
            {
                // One-off ask/notify (see cmd_ask): the request, as JSON.
                // "-": one line on standard input, which the caller (`y-run
                // mcp`) then holds open for as long as it wants the answer.
                o.once_request = need("--once");
                if (o.once_request == "-")
                {
                    o.once_until_eof = true;
                    o.once_request = read_stdin_line();
                }
                if (!yrun::json::Value::parse(o.once_request))
                {
                    std::cerr << "y-run run: --once needs an ask/1 request (JSON)\n";
                    return kExitUsage;
                }
                o.no_child = true;
            }
            else
            {
                std::cerr << "y-run run: unknown option '" << a
                          << "'. Put the program after --. See `yagent run --help`.\n";
                return kExitUsage;
            }
        }

        // The token first, so its descriptor is closed before anything else.
        if (token_fd >= 0)
            o.token = read_token_fd(token_fd);
        else if (!token_file.empty())
        {
            std::ifstream f(token_file);
            if (!f)
            {
                const std::string error = "cannot read token file '" + token_file +
                                          "'. Check the path and file permissions.";
                if (!o.once_request.empty())
                    return fail_json("unavailable", error, kExitUnavailable);
                std::cerr << "y-run run: " << error << "\n";
                return kExitUnavailable;
            }
            std::stringstream ss;
            ss << f.rdbuf();
            o.token = yrun::trim(ss.str());
        }

        if (o.name.empty())
        {
            std::cerr << "y-run run: --name NAME is required; the phone uses /NAME. See `yagent run --help`.\n";
            return kExitUsage;
        }
        for (const auto &s : yrun::split(sessions, ','))
        {
            const std::string t = yrun::trim(s);
            if (!t.empty())
                o.sessions.push_back(t);
        }
        if (o.sessions.empty())
        {
            // Setup fails without a session grant (never a broadcast).
            std::cerr << "y-run run: --sessions IDS is required. Run `yagent session list` "
                         "to find paired session IDs.\n";
            return kExitUsage;
        }
        if (o.no_child && !o.command.empty())
        {
            std::cerr << "y-run run: --no-child cannot be used with a program. Remove --no-child "
                         "or the command after --.\n";
            return kExitUsage;
        }
        if (!o.no_child && o.command.empty())
        {
            std::cerr << "y-run run: no program specified. Add -- COMMAND [ARGS...], "
                         "or use --no-child to serve ask/notify requests.\n";
            return kExitUsage;
        }
        if (o.token.empty())
        {
            if (!o.once_request.empty())
                return fail_json("unavailable", "no agent token (start it through `yagent`)", kExitUnavailable);
            std::cerr << "y-run run: no agent token — start it with `yagent run`, which "
                         "provisions the agent with the daemon\n";
            return kExitUnavailable;
        }
        if (!profile_given && !o.command.empty())
        {
            o.profile = yrun::profile_for_command(o.command);
            if (o.profile != "generic")
                std::cerr << "y-run: using the " << o.profile << " profile for "
                          << yrun::os::program_name(o.command.front()) << " (--profile to change)\n";
        }
        if (o.plugin_socket.empty())
        {
            const char *env = std::getenv("YAGENTD_PLUGIN_SOCKET");
            if (env && *env)
                o.plugin_socket = env;
            else
            {
                if (!o.once_request.empty())
                    return fail_json("unavailable", "no plugin socket (start it through `yagent`)",
                                     kExitUnavailable);
                std::cerr << "y-run run: no plugin socket (start it with `yagent run`)\n";
                return kExitUnavailable;
            }
        }
        return yrun::run_wrapper(o);
    }

    // ---------------------------------------------------------------------
    // ask / notify (client mode)
    // ---------------------------------------------------------------------

    std::string resolve_socket(const std::string &agent)
    {
        if (!agent.empty())
            return yrun::agent_socket_path(agent);
        const char *env = std::getenv("YRUN_SOCKET");
        return (env && *env) ? env : std::string{};
    }

    // A request to the run this program belongs to, through $YRUN_SOCKET,
    // names that run: another one may have its name and socket by now.
    void from_parent_run(yrun::json::Value &req)
    {
        if (const char *run = std::getenv("YRUN_RUN"); run && *run)
            req.set("run", run);
    }

    bool executable(const std::string &path)
    {
        return !path.empty() && agent::plugin::util::is_executable_file(path);
    }

    // yagent: the one that started us, next to us, or on PATH.
    std::string yagent_launcher()
    {
        const std::string beside =
            yrun::self_exe_dir() + yrun::os::path_separator() + "yagent" + agent::plugin::util::kExecutableSuffix;
        if (const char *env = std::getenv("YAGENT_BIN"); env && *env)
            return env;
        if (!yrun::self_exe_dir().empty() && executable(beside))
            return beside;
        return "yagent";
    }

    // Send `req` to the agent. When `agent` is named and no wrapper by that
    // name is running, ask once as that agent instead: through `yagent run
    // --once`, which provisions it with the daemon and hands this binary its
    // token, in --sessions or else the sessions of the wrapper we run inside
    // (the phones this terminal already answers to). Never returns on that
    // path. `exit_of` maps the response status to the exit code.
    //
    // `one_off` goes straight to that path. A running wrapper's socket is per
    // user, not per daemon: a wrapper of that name on another daemon would
    // otherwise take the request and send it to its own sessions.
    int call_agent(const std::string &agent, const std::string &sessions,
                   yrun::json::Value req, int wait_ms, int (*exit_of)(const std::string &),
                   bool one_off = false)
    {
        const std::string socket = resolve_socket(agent);
        if (socket.empty())
            return fail_json("unavailable", "no agent: run inside `yagent run`, or pass --agent NAME",
                             kExitUnavailable);
        if (agent.empty())
            from_parent_run(req);
        if (!one_off)
        {
            std::string err;
            bool no_server = false;
            if (auto rsp = yrun::ask_call(socket, req, wait_ms, &err, &no_server))
            {
                print_result(*rsp);
                return exit_of(rsp->get_string("status"));
            }
            if (!no_server || agent.empty())
                return fail_json("unavailable", err, kExitUnavailable);
        }

        std::string use = sessions;
        std::string where = "sessions " + sessions;
        const char *outer = std::getenv("YRUN_SOCKET");
        if (use.empty() && outer && *outer && std::string(outer) != socket)
        {
            auto hello = yrun::json::Value::object();
            hello.set("v", yrun::kAskProtocol);
            hello.set("op", "hello");
            from_parent_run(hello);
            std::string herr;
            if (auto h = yrun::ask_call(outer, hello, 5000, &herr);
                h && h->get_bool("online") && h->find("sessions"))
            {
                for (const auto &id : h->find("sessions")->items())
                {
                    if (id.is_string())
                        use += (use.empty() ? "" : ",") + id.as_string();
                }
                where = "the sessions of agent '" + h->get_string("agent") + "'";
            }
        }
        if (use.empty())
            return fail_json("unavailable",
                             "agent '" + agent + "' is not running. Add --sessions ID for a one-off "
                                                 "request, or start it with `yagent run --name " +
                                 agent +
                                 " --sessions ID --no-child`. Find IDs with `yagent session list`.",
                             kExitUnavailable);

        const std::string launcher = yagent_launcher();
        if (one_off)
            std::fprintf(stderr, "y-run: asking once as agent '%s' in %s.\n", agent.c_str(), where.c_str());
        else
            std::fprintf(stderr,
                         "y-run: agent '%s' is not running; starting it for this request in %s.\n",
                         agent.c_str(), where.c_str());
        std::vector<std::string> args = {launcher, "run", "--name", agent, "--sessions", use, "--no-child",
                                         "--once", req.dump()};
        if (const std::string self = yrun::self_exe_path(); !self.empty())
        {
            // The same y-run serves it, whatever yagent's own lookup would pick.
            args.insert(args.begin() + 2, {"--y-run", self});
        }
        // Replaces this process (Windows: runs it and passes its exit code on).
        if (const int rc = yrun::os::run_in_place(args); rc >= 0)
            return rc;
        return fail_json("unavailable",
                         "cannot start yagent for this request: " + std::string(std::strerror(errno)) +
                             ". Add yagent to PATH or set YAGENT_BIN to its executable path.",
                         kExitUnavailable);
    }

    int cmd_ask(int argc, char **argv)
    {
        std::string question, agent, sessions, kind = "approval", priority = "normal";
        std::optional<std::string> subject;
        long long timeout = static_cast<long long>(yrun::kMaxAskSeconds);
        bool multi = false, other = false, positional = false, one_off = false;
        auto options = yrun::json::Value::array();
        auto fields = yrun::json::Value::array();
        for (int i = 0; i < argc; ++i)
        {
            const std::string a = argv[i];
            auto value = [&]() -> std::string
            {
                if (i + 1 >= argc)
                {
                    std::exit(fail_json("error", a + " requires a value. See `yagent ask --help`.", kExitUsage));
                }
                return argv[++i];
            };
            if (!positional && is_help(a))
            {
                print_ask_help();
                return 0;
            }
            if (!positional && a == "--")
            {
                positional = true;
                continue;
            }
            if (positional)
            {
                if (!question.empty())
                    return fail_json("error", "expected one question. Enclose it in quotes.", kExitUsage);
                question = a;
            }
            else if (a == "--kind")
                kind = value();
            else if (a == "--option")
            {
                const std::string spec = value();
                const auto eq = spec.find('=');
                auto opt = yrun::json::Value::object();
                opt.set("key", eq == std::string::npos ? spec : spec.substr(0, eq));
                opt.set("label", eq == std::string::npos ? spec : spec.substr(eq + 1));
                if (opt.get_string("key").empty())
                    return fail_json("error", "--option needs KEY=Label", kExitUsage);
                options.push_back(opt);
            }
            else if (a == "--field")
            {
                std::string err;
                auto f = yrun::field_from_spec(value(), &err);
                if (!f)
                    return fail_json("error", err, kExitUsage);
                fields.push_back(*f);
            }
            else if (a == "--options-json")
            {
                std::string err;
                auto doc = yrun::json::Value::parse(value(), &err);
                if (!doc)
                    return fail_json("error", "--options-json: " + err, kExitUsage);
                const yrun::json::Value *list = doc->is_array() ? &*doc : doc->find("options");
                if (doc->is_object())
                {
                    multi = doc->get_bool("multi", multi);
                    other = doc->get_bool("other", other);
                    if (const auto *fl = doc->find("fields"))
                    {
                        if (!fl->is_array())
                            return fail_json("error", "--options-json: \"fields\" must be an array", kExitUsage);
                        for (const auto &f : fl->items())
                        {
                            std::string why;
                            if (!yrun::parse_field(f, &why))
                                return fail_json("error", "--options-json: " + why, kExitUsage);
                            fields.push_back(f);
                        }
                    }
                }
                if (list && !list->is_array())
                    return fail_json("error", "--options-json needs an options array", kExitUsage);
                if (!list && !(doc->is_object() && doc->contains("fields")))
                    return fail_json("error", "--options-json needs options or fields", kExitUsage);
                if (list)
                {
                    for (const auto &o : list->items())
                        options.push_back(o);
                }
            }
            else if (a == "--multi")
                multi = true;
            else if (a == "--one-off")
                one_off = true;
            else if (a == "--other")
                other = true;
            else if (a == "--agent")
                agent = value();
            else if (a == "--sessions")
                sessions = value();
            else if (a == "--timeout")
            {
                const std::string t = value();
                if (t.empty() || t.find_first_not_of("0123456789") != std::string::npos || t.size() > 6)
                    return fail_json("error", "--timeout must be an integer from 5 to 7200 seconds.", kExitUsage);
                timeout = std::stoll(t);
            }
            else if (a == "--priority")
                priority = value();
            else if (a == "--subject")
                subject = value();
            else if (a == "--json")
                continue; // output is always JSON
            else if (a.size() > 1 && a[0] == '-')
                return fail_json("error", "unknown option '" + a + "'. See `yagent ask --help`.", kExitUsage);
            else if (question.empty())
                question = a;
            else
                return fail_json("error", "expected one question. Enclose it in quotes.", kExitUsage);
        }
        if (yrun::trim(question).empty())
            return fail_json("error", "a question is required. Use yagent ask \"QUESTION\" [options]. See `yagent ask --help`.",
                             kExitUsage);
        if (kind != "approval" && kind != "choice" && kind != "text" && kind != "form")
            return fail_json("error", "--kind must be approval, choice, text or form", kExitUsage);
        if (priority != "high" && priority != "normal" && priority != "low")
            return fail_json("error", "--priority must be high, normal or low", kExitUsage);
        if (timeout < 5 || timeout > static_cast<long long>(yrun::kMaxAskSeconds))
            return fail_json("error", "--timeout must be 5-7200 seconds", kExitUsage);
        if (kind == "choice" && options.items().empty())
            return fail_json("error", "a choice needs --option KEY=Label", kExitUsage);
        if (kind == "form" && fields.items().empty())
            return fail_json("error", "a form needs --field KEY[:TYPE]", kExitUsage);
        if (kind == "form" && !options.items().empty())
            return fail_json("error", "a form takes --field values, not --option", kExitUsage);
        if (subject && !yrun::valid_subject(*subject))
            return fail_json("error", "--subject must be 1-" + std::to_string(yrun::kMaxSubjectBytes) + " bytes without control characters", kExitUsage);
        if (!sessions.empty() && agent.empty())
            return fail_json("error", "--sessions requires --agent NAME for a one-off request.", kExitUsage);
        if (one_off && (agent.empty() || sessions.empty()))
            return fail_json("error", "--one-off requires --agent NAME and --sessions IDS.", kExitUsage);

        auto req = yrun::json::Value::object();
        req.set("v", yrun::kAskProtocol);
        req.set("op", "ask");
        if (subject)
            req.set("subject", *subject);
        req.set("question", question);
        req.set("kind", kind);
        if (!options.items().empty())
            req.set("options", options);
        if (!fields.items().empty())
            req.set("fields", fields);
        req.set("multi", multi);
        req.set("other", other);
        req.set("timeout", timeout);
        req.set("priority", priority);
        return call_agent(agent, sessions, req, static_cast<int>(timeout * 1000 + 30000),
                          &yrun::ask_exit_code, one_off);
    }

    int cmd_notify(int argc, char **argv)
    {
        std::string text, agent, sessions, priority = "normal";
        bool positional = false, one_off = false;
        for (int i = 0; i < argc; ++i)
        {
            const std::string a = argv[i];
            if (!positional && is_help(a))
            {
                print_notify_help();
                return 0;
            }
            if (!positional && a == "--")
            {
                positional = true;
                continue;
            }
            if (positional)
            {
                if (!text.empty())
                    return fail_json("error", "expected one message. Enclose it in quotes.", kExitUsage);
                text = a;
            }
            else if (a == "--agent" || a == "--priority" || a == "--sessions")
            {
                if (i + 1 >= argc)
                    return fail_json("error", a + " requires a value. See `yagent notify --help`.", kExitUsage);
                (a == "--agent" ? agent : a == "--sessions" ? sessions
                                                            : priority) = argv[++i];
            }
            else if (a == "--one-off")
                one_off = true;
            else if (a == "--json")
                continue;
            else if (a.size() > 1 && a[0] == '-')
                return fail_json("error", "unknown option '" + a + "'. See `yagent notify --help`.", kExitUsage);
            else if (text.empty())
                text = a;
            else
                return fail_json("error", "expected one message. Enclose it in quotes.", kExitUsage);
        }
        if (yrun::trim(text).empty())
            return fail_json("error", "a message is required. Use yagent notify \"TEXT\" [options]. See `yagent notify --help`.", kExitUsage);
        if (priority != "high" && priority != "normal" && priority != "low")
            return fail_json("error", "--priority must be high, normal or low", kExitUsage);
        if (!sessions.empty() && agent.empty())
            return fail_json("error", "--sessions requires --agent NAME for a one-off request.", kExitUsage);
        if (one_off && (agent.empty() || sessions.empty()))
            return fail_json("error", "--one-off requires --agent NAME and --sessions IDS.", kExitUsage);
        auto req = yrun::json::Value::object();
        req.set("v", yrun::kAskProtocol);
        req.set("op", "notify");
        req.set("text", text);
        req.set("priority", priority);
        return call_agent(agent, sessions, req, 60000, &yrun::notify_exit_code, one_off);
    }

    // ---------------------------------------------------------------------
    // mcp
    // ---------------------------------------------------------------------

    // How `y-run mcp` reaches the phone, one call per question or message:
    // the run it is inside, else a running agent of the name, else a one-off
    // agent, each on a connection of its own, so requests do not replace or
    // wait for each other. A name serves one one-off at a time (across
    // clients too), so the next free of NAME, NAME-2, ... is used.
    class McpRoute
    {
    public:
        McpRoute(std::string agent, std::string sessions)
            : explicit_(!agent.empty() || !sessions.empty()), agent_(agent.empty() ? "mcp" : std::move(agent)),
              sessions_(std::move(sessions))
        {
        }

        yrun::json::Value call(const yrun::json::Value &request, yrun::CancelToken &cancel)
        {
            const int wait_ms = request.get_string("op") == "ask"
                                    ? static_cast<int>(request.get_int("timeout") * 1000 + 30000)
                                    : 60000;
            const char *parent = std::getenv("YRUN_SOCKET");
            if (!explicit_ && parent && *parent)
            {
                auto req = request;
                from_parent_run(req);
                if (auto r = over_socket(parent, req, wait_ms, cancel))
                    return *r;
                // Never another agent instead: it may answer to other phones.
                return result("unavailable", "the `yagent run` this program was started in has ended");
            }
            // With --sessions the request must reach those phones, and a
            // running agent keeps its own: it is not used then.
            if (sessions_.empty())
            {
                if (auto r = over_socket(yrun::agent_socket_path(agent_), request, wait_ms, cancel))
                    return *r;
            }
            constexpr int kNames = 16;
            for (int i = 1; i <= kNames; ++i)
            {
                if (cancel.cancelled())
                    return result("cancelled", "");
                const std::string name = i == 1 ? agent_ : agent_ + "-" + std::to_string(i);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (!used_.insert(name).second)
                        continue;
                }
                auto r = one_off(name, request, cancel);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    used_.erase(name);
                }
                if (r.get_string("reason") != "name_in_use")
                    return r;
            }
            return result("unavailable", "too many requests are open as '" + agent_ + "'");
        }

    private:
        static yrun::json::Value result(const char *status, const std::string &error)
        {
            auto v = yrun::json::Value::object();
            v.set("status", status);
            if (!error.empty())
                v.set("error", error);
            return v;
        }

        // nullopt: nothing listens there.
        static std::optional<yrun::json::Value> over_socket(const std::string &socket, const yrun::json::Value &req,
                                                            int wait_ms, yrun::CancelToken &cancel)
        {
            std::string err;
            bool no_server = false;
            if (auto r = yrun::ask_call(socket, req, wait_ms, &err, &no_server, &cancel.flag()))
                return r;
            if (cancel.cancelled())
                return result("cancelled", "");
            if (no_server)
                return std::nullopt;
            return result("unavailable", err);
        }

        yrun::json::Value one_off(const std::string &name, const yrun::json::Value &request,
                                  yrun::CancelToken &cancel)
        {
            std::vector<std::string> args = {yagent_launcher(), "run"};
            if (const std::string self = yrun::self_exe_path(); !self.empty())
                args.insert(args.end(), {"--y-run", self});
            args.insert(args.end(), {"--name", name});
            if (!sessions_.empty())
                args.insert(args.end(), {"--sessions", sessions_});
            args.insert(args.end(), {"--no-child", "--once", "-"});
            auto child = std::make_shared<yrun::os::PipedChild>();
            if (!child->start(args))
                return result("unavailable", "cannot start " + args[0] + ": " + std::strerror(errno));
            child->write(request.dump() + "\n");
            // The end of its input withdraws the question; so does this
            // process going away, however it ends.
            cancel.on_cancel([child]
                             { child->close_input(); });
            const std::string out = child->read_all(1u << 20);
            cancel.on_cancel(nullptr);
            auto r = yrun::json::Value::parse(out.substr(0, out.find('\n')));
            if (!r || !r->is_object())
                return result("unavailable", "the one-off agent ended without a result; its messages are in this "
                                             "MCP server's log");
            return *r;
        }

        const bool explicit_;
        const std::string agent_, sessions_;
        std::mutex mu_;
        std::set<std::string> used_;
    };

    int cmd_mcp(int argc, char **argv)
    {
        std::string agent, sessions;
        int wait = yrun::McpServer::kDefaultWaitSeconds;
        for (int i = 0; i < argc; ++i)
        {
            const std::string a = argv[i];
            if (is_help(a))
            {
                print_mcp_help();
                return 0;
            }
            // Standard output is the client's: errors go to stderr.
            if (a != "--agent" && a != "--sessions" && a != "--wait")
            {
                std::cerr << "y-run mcp: unknown option '" << a << "'. See `yagent mcp --help`.\n";
                return kExitUsage;
            }
            const std::string v = i + 1 < argc ? argv[++i] : "";
            if (v.empty())
            {
                std::cerr << "y-run mcp: " << a << " requires a value. See `yagent mcp --help`.\n";
                return kExitUsage;
            }
            if (a == "--agent")
                agent = v;
            else if (a == "--sessions")
                sessions = v;
            else
            {
                std::size_t n = 0;
                if (!parse_size(v, n) || n < 5 || n > yrun::kMaxAskSeconds)
                {
                    std::cerr << "y-run mcp: --wait must be 5-7200 seconds.\n";
                    return kExitUsage;
                }
                wait = static_cast<int>(n);
            }
        }
#ifdef SIGPIPE
        std::signal(SIGPIPE, SIG_IGN); // the client going away is seen on stdin
#endif
        McpRoute route(agent, sessions);
        yrun::McpServer server([&](const yrun::json::Value &req, yrun::CancelToken &cancel)
                               { return route.call(req, cancel); },
                               [](const std::string &line)
                               {
                                   std::fwrite(line.data(), 1, line.size(), stdout);
                                   std::fputc('\n', stdout);
                                   std::fflush(stdout);
                               },
                               wait);
        constexpr std::size_t kMaxLine = 4u << 20;
        std::string buf;
        char chunk[65536];
        while (true)
        {
            const std::ptrdiff_t n = yrun::os::read_stdin(chunk, sizeof(chunk));
            if (n <= 0)
                break;
            buf.append(chunk, static_cast<std::size_t>(n));
            std::size_t start = 0;
            for (std::size_t nl; (nl = buf.find('\n', start)) != std::string::npos; start = nl + 1)
                server.handle_line(buf.substr(start, nl - start));
            buf.erase(0, start);
            if (buf.size() > kMaxLine)
            {
                std::cerr << "y-run mcp: a message is over 4 MiB; stopping.\n";
                break;
            }
        }
        // Open questions are withdrawn. A one-off agent finishes that by
        // itself, so a slow one does not hold the client up.
        server.shutdown(3000);
        std::cerr.flush();
        std::_Exit(0);
    }

    // A field of a hook's JSON: a key, or a dotted path into objects and arrays.
    // Strings as they are, other scalars as JSON text, "" when absent.
    std::string hook_field(const yrun::json::Value &doc, const std::string &path)
    {
        const yrun::json::Value *v = &doc;
        for (const auto &key : yrun::split(path, '.'))
        {
            std::size_t index = 0;
            if (v->is_array() && parse_size(key, index) && index < v->items().size())
                v = &v->items()[index];
            else
                v = v->is_object() ? v->find(key) : nullptr;
            if (!v)
                return {};
        }
        if (v->is_string())
            return v->as_string();
        return v->is_null() || v->is_object() || v->is_array() ? std::string{} : v->dump();
    }

    // Copilot's agentStop supplies a path, not the answer. Its JSONL writer
    // can lag the hook. Wait briefly for this invocation's marker and take
    // only the final message of its completed turn, never a previous answer.
    std::string copilot_answer(const yrun::json::Value &event)
    {
        const auto session = event.get_string("sessionId");
        const auto timestamp = event.get_int("timestamp");
        const auto path = event.get_string("transcriptPath");
        if (event.get_string("stopReason") != "end_turn" || event.find("agentId") ||
            session.empty() || timestamp <= 0 || path.find('\0') != std::string::npos ||
            !(path.ends_with("/" + session + "/events.jsonl") || path.ends_with("\\" + session + "\\events.jsonl")))
            return {};

        const std::filesystem::path transcript(std::u8string(path.begin(), path.end()));
        std::streamoff window = 16384;
        std::streamoff previous = -1;
        for (int attempt = 0; attempt < 30; ++attempt)
        {
            if (attempt)
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            // A fast first turn can finish before events.jsonl exists.
            if (!yrun::os::is_regular_file(path))
                continue;
            std::ifstream file(transcript, std::ios::binary | std::ios::ate);
            const std::streamoff size = file.tellg();
            if (size <= 0 || size == previous)
                continue;
            previous = size;
            const auto count = std::min(window, size);
            std::string tail(static_cast<std::size_t>(count), '\0');
            file.seekg(size - count);
            if (!file.read(tail.data(), count))
                continue;
            bool matched = false;
            std::string turn;
            std::string_view lines(tail);
            while (!lines.empty())
            {
                const auto nl = lines.rfind('\n');
                if (nl == std::string_view::npos && count < size)
                    break; // partial first record
                const auto line = nl == std::string_view::npos ? lines : lines.substr(nl + 1);
                lines = nl == std::string_view::npos ? std::string_view{} : lines.substr(0, nl);
                if (line.empty())
                    continue;
                const auto record = yrun::json::Value::parse(line);
                if (!record)
                    break;
                const auto type = record->get_string("type");
                const auto *data = record->find("data");
                if (!data || !data->is_object())
                    continue;
                if (!matched)
                {
                    if (type == "assistant.turn_end" || type == "user.message")
                        break;
                    if (type == "hook.start" && data->get_string("hookType") == "agentStop")
                    {
                        const auto *input = data->find("input");
                        if (!input || input->get_string("sessionId") != session ||
                            input->get_int("timestamp") != timestamp)
                            break;
                        matched = true;
                    }
                    continue;
                }
                if (type == "assistant.turn_end" && turn.empty())
                    turn = data->get_string("turnId");
                else if (type == "assistant.message")
                {
                    const auto *tools = data->find("toolRequests");
                    if (turn.empty() || data->get_string("turnId") != turn || record->find("agentId") ||
                        (tools && tools->is_array() && !tools->items().empty()))
                        return {};
                    return data->get_string("content");
                }
                else if (type == "assistant.turn_start" || type == "user.message" || type == "assistant.turn_end")
                    return {};
            }
            if (matched && count < size && window < static_cast<std::streamoff>(yrun::kMaxAskRequestBytes))
            {
                window *= 2;
                previous = -1;
            }
        }
        return {};
    }

    // Antigravity numbers a conversation's steps. Its PreInvocation hook, before
    // each model call, says how many there are, and the wrapper keeps that
    // number (`y-run hook --agy-step`); the turn's final reply is the last
    // call's, so its step is at or after it. Nothing else tells it from an
    // earlier turn's: the prompt can be the same, and the transcript can lag.
    std::optional<yrun::json::Value> agy_step(const std::string &socket, const yrun::json::Value &event, bool note)
    {
        const auto id = event.get_string("conversationId");
        const long long step = event.get_int("initialNumSteps");
        if (id.empty() || event.get_string("rootConversationId", id) != id || (note && step <= 0))
            return std::nullopt;
        auto req = yrun::json::Value::object();
        req.set("v", yrun::kAskProtocol);
        req.set("op", "step");
        req.set("conversation", id);
        if (note)
            req.set("step", step);
        from_parent_run(req);
        std::string err;
        auto response = yrun::ask_call(socket, req, 2000, &err);
        if (!response || response->get_string("status") != "accepted")
        {
            std::cerr << "y-run hook: " << (response ? response->get_string("error", "refused") : err) << "\n";
            return std::nullopt;
        }
        return response;
    }

    // Antigravity's Stop hook supplies a transcript's path. Its last record is
    // the turn's final reply, once it is written: the file can lag the hook, so
    // wait briefly for one whose step is this turn's.
    std::string agy_answer(const std::string &socket, const yrun::json::Value &event)
    {
        const auto id = event.get_string("conversationId");
        auto path = event.get_string("transcriptPath");
        std::replace(path.begin(), path.end(), '\\', '/');
        // Asked first: the number is good for one turn, a cancelled one too.
        const auto turn = agy_step(socket, event, /*note*/ false);
        const long long first_step = turn ? turn->get_int("step") : 0;
        if (first_step <= 0 || event.get_string("terminationReason") == "USER_CANCELED" ||
            path.find('\0') != std::string::npos ||
            !(path.ends_with("/" + id + "/.system_generated/logs/transcript_full.jsonl") ||
              path.ends_with("/" + id + "/.system_generated/logs/transcript.jsonl")))
            return {};
        const std::filesystem::path transcript(std::u8string(path.begin(), path.end()));
        std::streamoff window = 65536;
        for (int attempt = 0; attempt < 30; ++attempt)
        {
            if (attempt)
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            if (!yrun::os::is_regular_file(path))
                continue;
            std::ifstream file(transcript, std::ios::binary | std::ios::ate);
            const std::streamoff size = file.tellg();
            if (size <= 0)
                continue;
            bool grow = true;
            while (grow)
            {
                const auto count = std::min(window, size);
                std::string tail(static_cast<std::size_t>(count), '\0');
                file.seekg(size - count);
                if (!file.read(tail.data(), count))
                    break;
                grow = count < size && window < static_cast<std::streamoff>(yrun::kMaxAskRequestBytes);
                std::string_view lines(tail);
                while (!lines.empty())
                {
                    const auto nl = lines.rfind('\n');
                    if (nl == std::string_view::npos && count < size)
                        break; // partial first record: read more
                    const auto line = nl == std::string_view::npos ? lines : lines.substr(nl + 1);
                    lines = nl == std::string_view::npos ? std::string_view{} : lines.substr(0, nl);
                    if (line.empty())
                        continue;
                    const auto record = yrun::json::Value::parse(line);
                    const std::string type = record ? record->get_string("type") : "";
                    if (record && type != "USER_INPUT" && record->get_string("source") != "MODEL")
                        continue; // a note of the program's own
                    const auto *tools = record ? record->find("tool_calls") : nullptr;
                    if (type == "PLANNER_RESPONSE" && record->get_string("status") == "DONE" &&
                        !(tools && tools->is_array() && !tools->items().empty()) &&
                        record->get_int("step_index") >= first_step)
                    {
                        if (auto answer = record->get_string("content"); !yrun::trim(answer).empty())
                            return answer;
                    }
                    grow = false; // being written, or no final reply of this turn (yet)
                    break;
                }
                if (grow)
                    window *= 2;
            }
        }
        return {};
    }

    // `y-run hook`: what a program's own hook runs, wired in by its profile's
    // launch rule (Claude Code: Stop and StopFailure). Takes the hook's JSON
    // object — the last argument when it is one (programs that run a notify
    // command with the event as an argument), else stdin — and hands the
    // final answer (--text FIELD) and any error (--error FIELD, repeatable,
    // joined) to the wrapper it runs under, through $YRUN_SOCKET. --when
    // FIELD=VALUE (repeatable) acts only on matching events. Prints nothing
    // and always exits 0: a hook must never block or change the program.
    int cmd_hook(int argc, char **argv)
    {
        std::string text_field, payload;
        bool copilot = false, agy = false, step = false;
        std::vector<std::string> error_fields;
        std::vector<std::pair<std::string, std::string>> when, skip_prefix;
        for (int i = 0; i < argc; ++i)
        {
            const std::string a = argv[i];
            if (is_help(a))
            {
                print_hook_help();
                return 0;
            }
            if (a == "--copilot")
                copilot = true;
            else if (a == "--agy" || a == "--agy-step")
            {
                (a == "--agy" ? agy : step) = true;
                std::cout << "{}\n"; // it reads a JSON decision: none
            }
            else if (a == "--text" || a == "--error" || a == "--when" || a == "--skip-prefix")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "y-run hook: " << a << " requires a value. See `y-run hook --help`.\n";
                    return 0;
                }
                const std::string v = argv[++i];
                if (a == "--text")
                    text_field = v;
                else if (a == "--error")
                    error_fields.push_back(v);
                else if (const auto eq = v.find('='); eq != std::string::npos && eq > 0 &&
                                                      (a == "--when" || eq + 1 < v.size()))
                    (a == "--when" ? when : skip_prefix).emplace_back(v.substr(0, eq), v.substr(eq + 1));
                else
                {
                    std::cerr << "y-run hook: " << a << " requires FIELD=VALUE. No event was forwarded.\n";
                    return 0;
                }
            }
            else if (a.size() > 1 && a[0] == '-')
            {
                std::cerr << "y-run hook: unknown option '" << a << "'. See `y-run hook --help`.\n";
                return 0;
            }
            else if (!payload.empty())
            {
                std::cerr << "y-run hook: expected one JSON event. Enclose it in quotes.\n";
                return 0;
            }
            else
                payload = a; // the event, as an argument
        }
        if (!copilot && !agy && !step && text_field.empty())
        {
            std::cerr << "y-run hook: --text FIELD is required. See `y-run hook --help`.\n";
            return 0;
        }
        if (payload.empty() && !yrun::os::stdin_is_terminal())
        {
            char buf[65536];
            for (std::ptrdiff_t n; (n = yrun::os::read_stdin(buf, sizeof(buf))) != 0;)
            {
                if (n < 0)
                {
                    std::cerr << "y-run hook: cannot read the event: " << std::strerror(errno) << "\n";
                    return 0;
                }
                if (payload.size() + static_cast<std::size_t>(n) > yrun::kMaxAskRequestBytes)
                {
                    std::cerr << "y-run hook: the JSON event exceeds 64 MiB\n";
                    return 0;
                }
                payload.append(buf, static_cast<std::size_t>(n));
            }
        }
        const char *socket = std::getenv("YRUN_SOCKET");
        if (!socket || !*socket)
            return 0; // not under y-run
        const auto doc = yrun::json::Value::parse(payload);
        if (!doc || !doc->is_object())
        {
            std::cerr << "y-run hook: the event is not a JSON object\n";
            return 0;
        }
        if (step)
        {
            agy_step(socket, *doc, /*note*/ true);
            return 0;
        }
        for (const auto &[field, value] : when)
        {
            if (hook_field(*doc, field) != value)
                return 0; // not an event this hook answers
        }
        for (const auto &[field, prefix] : skip_prefix)
        {
            if (hook_field(*doc, field).starts_with(prefix))
                return 0;
        }
        std::string error;
        for (const auto &f : error_fields)
        {
            if (const std::string e = yrun::trim(hook_field(*doc, f)); !e.empty())
                error += (error.empty() ? "" : ": ") + e;
        }
        const std::string text = copilot ? copilot_answer(*doc) : agy ? agy_answer(socket, *doc)
                                                                      : hook_field(*doc, text_field);
        if (text.size() > yrun::kMaxAnswerBytes ||
            error.size() > yrun::kMaxAnswerBytes - text.size())
        {
            std::cerr << "y-run hook: the answer exceeds 10 MiB (text and errors combined)\n";
            return 0;
        }
        auto req = yrun::json::Value::object();
        req.set("v", yrun::kAskProtocol);
        req.set("op", "answer");
        req.set("text", text);
        if (!error.empty())
            req.set("error", error);
        if (yrun::trim(req.get_string("text")).empty() && error.empty())
            return 0;
        from_parent_run(req);
        std::string err;
        const auto response = yrun::ask_call(socket, req, 5000, &err);
        if (!response)
            std::cerr << "y-run hook: " << err << "\n";
        else if (response->get_string("status") != "accepted")
            std::cerr << "y-run hook: answer was not accepted: "
                      << response->get_string("error", response->get_string("status")) << "\n";
        return 0;
    }

    // `y-run replay`: what the screen model and the profile make of a
    // recorded session — the evaluation loop for a profile. No daemon, no network.
    int cmd_replay(int argc, char **argv)
    {
        std::string profile_name = "generic", file;
        int cols = 120, rows = 40;
        bool positional = false;
        for (int i = 0; i < argc; ++i)
        {
            const std::string a = argv[i];
            if (!positional && is_help(a))
            {
                print_replay_help();
                return 0;
            }
            if (!positional && a == "--")
            {
                positional = true;
                continue;
            }
            if (!positional && (a == "--profile" || a == "--cols" || a == "--rows"))
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "y-run replay: " << a << " requires a value. See `y-run replay --help`.\n";
                    return kExitUsage;
                }
                const std::string v = argv[++i];
                if (a == "--profile")
                    profile_name = v;
                else
                {
                    std::size_t n = 0;
                    if (!parse_size(v, n) || n < 10 || n > 1000)
                    {
                        std::cerr << "y-run replay: " << a << " must be an integer from 10 to 1000.\n";
                        return kExitUsage;
                    }
                    (a == "--cols" ? cols : rows) = static_cast<int>(n);
                }
            }
            else if (!positional && a.size() > 1 && a[0] == '-')
            {
                std::cerr << "y-run replay: unknown option '" << a << "'. See `y-run replay --help`.\n";
                return kExitUsage;
            }
            else if (file.empty())
                file = a;
            else
            {
                std::cerr << "y-run replay: expected one recording file. See `y-run replay --help`.\n";
                return kExitUsage;
            }
        }
        if (file.empty())
        {
            std::cerr << "y-run replay: a recording file is required. See `y-run replay --help`.\n";
            return kExitUsage;
        }
        std::string err;
        auto profile = yrun::load_profile(profile_name, &err);
        if (!profile)
        {
            std::cerr << "y-run replay: " << err << "\n";
            return 1;
        }
        std::ifstream in(file, std::ios::binary);
        if (!in)
        {
            std::cerr << "y-run replay: cannot read '" << file << "'. Check the path and file permissions.\n";
            return 1;
        }
        std::stringstream ss;
        ss << in.rdbuf();
        const std::string bytes = ss.str();

        yrun::Screen screen(cols, rows);
        std::string last_sig;
        int cards = 0;
        // A prompt is listed once it is complete: one still being drawn (the
        // same question with more options, or more rows above it, in the next
        // chunk) is replaced by what it grows into.
        std::optional<yrun::DetectedPrompt> pending;
        std::optional<yrun::DetectedPrompt> open; // questions that may have scrolled away
        std::size_t pending_at = 0;
        auto print = [&]
        {
            if (!pending)
                return;
            const auto &p = *pending;
            if (p.kind == "menu" && p.labels.empty())
            {
                std::cout << "Input notice (no answer keys, at byte " << pending_at << "): " << p.question << "\n";
                pending.reset();
                return;
            }
            ++cards;
            std::cout << "Detected question " << cards << " (" << p.kind << (p.multi ? ", several choices" : "")
                      << ", at byte " << pending_at << "): " << p.question << "\n";
            for (const auto &d : p.detail)
                std::cout << "    | " << d << "\n";
            if (p.kind == "text")
                std::cout << "    (a text card: the answer is typed into its field, then submitted)\n";
            if (p.kind == "secret")
                std::cout << "    (a text card, if the terminal hides the input: a recording does not tell)\n";
            for (const auto &q : p.questions)
            {
                std::cout << "    ? " << q.title << "\n";
                for (const auto &o : q.options)
                    std::cout << "      - " << o << "\n";
            }
            if (!p.questions.empty())
                std::cout << "    (a card for each question: the answers are sent as one message)\n";
            for (std::size_t k = 0; k < p.labels.size(); ++k)
            {
                // Checkboxes: the keys that leave only this one checked, then submit.
                std::string keys;
                for (const auto &chunk : p.multi ? yrun::answer_keys_multi(p, {k}, profile->asks)
                                                 : yrun::answer_keys(p, k, profile->asks, false))
                    keys += yrun::json::quote(chunk) + " ";
                std::cout << "  " << (static_cast<int>(k) == p.cursor ? "\xE2\x9D\xAF " : "  ") << k + 1 << ") "
                          << (!p.multi ? "" : p.checked[k] ? "[x] "
                                                           : "[ ] ")
                          << p.labels[k]
                          << (static_cast<int>(k) == p.text_option ? " (then its text, as a message)" : "") << "   "
                          << (keys.empty() ? "[no keys: the selected button is not told on the screen]"
                                           : "[types " + keys + "]")
                          << "\n";
                if (k < p.descriptions.size() && !p.descriptions[k].empty())
                    std::cout << "        " << p.descriptions[k] << "\n"; // shown under the label
            }
            pending.reset();
        };
        auto grows_into = [](const yrun::DetectedPrompt &a, const yrun::DetectedPrompt &b)
        {
            return a.kind == b.kind && a.question == b.question && a.labels.size() <= b.labels.size() &&
                   std::equal(a.labels.begin(), a.labels.end(), b.labels.begin());
        };
        // Small steps, fine enough to see a prompt answered right after it was
        // drawn, that also end where a synchronized frame does (mid-frame the
        // screen is half redrawn and nothing is detected).
        constexpr std::size_t kChunk = 64;
        static const std::string kFrameEnd = "\x1b[?2026l";
        for (std::size_t off = 0, next = 0; off < bytes.size(); off = next)
        {
            next = std::min(off + kChunk, bytes.size());
            if (const auto end = bytes.find(kFrameEnd, off); end != std::string::npos && end + kFrameEnd.size() < next)
                next = end + kFrameEnd.size();
            screen.feed(std::string_view(bytes).substr(off, next - off));
            if (screen.synchronized_update())
                continue;
            auto p = yrun::detect_prompt(screen.text_rows(), screen.shown_cursor_row(), profile->asks,
                                         screen.background_rows(), open ? &*open : nullptr,
                                         screen.alt_screen() ? yrun::HiddenInput::No : yrun::HiddenInput::Keys,
                                         screen.wrapped_rows());
            if (!p || p->kind == "questions")
                open = p;
            const std::string sig = p ? p->signature : std::string{};
            if (sig == last_sig)
                continue;
            last_sig = sig;
            if (pending && !(p && grows_into(*pending, *p)))
                print();
            if (p)
            {
                pending = std::move(p);
                pending_at = next;
            }
        }
        print();
        if (cards == 0)
            std::cout << "No question cards detected (profile " << profile->name << " " << profile->version << ").\n";
        std::cout << "\nFinal phone screen (" << cols << "x" << rows
                  << (screen.alt_screen() ? ", alternate screen" : "") << ", " << screen.upward_moves()
                  << " in-place redraw moves):\n";
        // As a screen snapshot shows it: the rows as drawn (blank ones tidied).
        for (const auto &r : yrun::tidy_rows(screen.text_rows()))
            std::cout << "  " << r << "\n";

        // What a phone with the live screen hidden gets for this screen when
        // the program has no hook of its own (the screen fallback).
        std::optional<std::regex> input_row, echo_row;
        if (!profile->result.input_row.empty())
            input_row.emplace(profile->result.input_row);
        if (!profile->result.echo_row.empty())
            echo_row.emplace(profile->result.echo_row);
        bool cut = false;
        const auto answer_rows = yrun::result_rows(screen.text_rows(), input_row ? &*input_row : nullptr, &cut,
                                                   echo_row ? &*echo_row : nullptr, profile->result.side_panel);
        const std::string answer = yrun::format_result(answer_rows, cut, profile->limits.message_bytes, cols);
        std::cout << "\nFallback answer (no completion hook, live screen hidden):\n";
        if (answer.empty())
            std::cout << "  (No answer to send.)\n";
        std::istringstream lines(answer);
        for (std::string l; std::getline(lines, l);)
            std::cout << "  " << l << "\n";
        return 0;
    }

    int cmd_check_profile(int argc, char **argv)
    {
        if (argc == 1 && is_help(argv[0]))
        {
            print_profile_help();
            return 0;
        }
        if (argc != 1)
        {
            std::cerr << "y-run check-profile: expected one profile name or path. "
                         "See `y-run check-profile --help`.\n";
            return kExitUsage;
        }
        std::string err;
        std::vector<std::string> searched;
        auto p = yrun::load_profile(argv[0], &err, &searched);
        if (!p)
        {
            std::cerr << "y-run check-profile: " << err << "\n";
            return 1;
        }
        std::string files;
        if (p->multimedia.read)
            files = "attachments saved to " + p->multimedia.dir +
                    (p->multimedia.prompt.empty() ? "" : ", paths typed as a prompt");
        if (p->multimedia.write)
            files += std::string(files.empty() ? "" : "; ") + "/get";
        if (files.empty())
            files = "off";
        std::string detection;
        if (p->asks.parser_list)
        {
            for (const auto &name : p->asks.parsers)
                detection += (detection.empty() ? "" : ", ") + name;
        }
        else
        {
            for (const auto &[on, what] : {std::pair{p->asks.yes_no.enabled, "yes/no"},
                                           std::pair{p->asks.menu.enabled, "menus"},
                                           std::pair{p->asks.buttons.enabled, "buttons"}})
            {
                if (on)
                    detection += (detection.empty() ? "" : ", ") + std::string(what);
            }
        }
        for (const auto &[on, what] : {std::pair{p->asks.text.enabled, "text fields"},
                                       std::pair{p->asks.secret.enabled, "hidden input (passwords)"}})
        {
            if (on)
                detection += (detection.empty() ? "" : ", ") + std::string(what);
        }
        std::string launch;
        if (!p->launch.program.empty())
        {
            launch = "  Launch: adds " + std::to_string(p->launch.args.size()) + " argument(s), " +
                     std::to_string(p->launch.env.size()) + " variable(s), " +
                     std::to_string(p->launch.files.size()) + " file(s) to `" + p->launch.program + "`" +
                     (p->launch.hook ? " to forward final answers" : "") + "\n";
        }
        std::cout << "Valid profile: " << p->name << " " << p->version << "\n"
                  << "  Source: " << p->source << "\n"
                  << "  Output: " << p->render << "\n"
                  << "  Live screen at start: " << (p->live_screen ? "shown" : "hidden") << "\n"
                  << "  Input: " << (p->input_mode == "line" ? "one line per message" : "multiline prompts") << "\n"
                  << "  Input notices: " << (p->prompt_notice ? "on" : "off") << "\n"
                  << "  Input echo in line replies: " << (p->line_output.strip_input_echo ? "omitted" : "shown") << "\n"
                  << "  Idle prompt filters: " << p->line_output.prompt_patterns.size()
                  << (p->line_output.prompt_patterns.empty() ? ""
                      : p->line_output.show_prompt           ? " (the prompt ends each reply)"
                                                             : " (the prompt is left out)")
                  << (p->line_output.prompt_in_status && !p->line_output.prompt_patterns.empty() ? ", shown in the status" : "")
                  << "\n"
                  << "  Question detection: " << (detection.empty() ? "off" : detection) << "\n"
                  << launch
                  << "  Files: " << files << "\n"
                  << "  Output messages: one per burst, sent after " << p->limits.idle_flush_ms
                  << " ms of quiet, at the shell prompt, or after " << p->limits.batch_max_ms
                  << " ms of continuous output; at most " << p->limits.message_lines << " lines / "
                  << p->limits.message_bytes << " bytes (the middle is left out)\n"
                  << "  Terminal-output budget per prompt: " << p->limits.prompt_budget_bytes
                  << " bytes (each new prompt starts again; no session limit)\n"
                  << "  Output rate: " << p->limits.messages_per_minute << " messages/min (more waits)\n";
        return 0;
    }

} // namespace

int main(int argc, char **argv)
{
    // Windows: the console shows UTF-8 and ANSI sequences (nothing to do on
    // macOS and Linux).
    agent::plugin::util::prepare_terminal();
    if (argc >= 2)
    {
        // A helper y-run starts for itself (Windows: the console-mode probe
        // inside the pseudo console). Not a command anyone types.
        int rc = 0;
        if (yrun::os::run_internal_command(argc, argv, rc))
            return rc;
    }
    if (argc < 2)
    {
        print_help(std::cerr);
        return kExitUsage;
    }
    const std::string cmd = argv[1];
    if (cmd == "--version" || cmd == "-V" || cmd == "version")
    {
        std::cout << "y-run " << yrun::kVersion << "\n";
        return 0;
    }
    if (cmd == "help" && argc > 2)
    {
        if (argc == 3 && print_command_help(argv[2]))
            return 0;
        std::cerr << "y-run: expected a command name after help. See `y-run --help`.\n";
        return kExitUsage;
    }
    if (is_help(cmd) || cmd == "help")
    {
        print_help();
        return 0;
    }
    if (cmd == "run")
        return cmd_run(argc - 2, argv + 2);
    if (cmd == "ask")
        return cmd_ask(argc - 2, argv + 2);
    if (cmd == "notify")
        return cmd_notify(argc - 2, argv + 2);
    if (cmd == "mcp")
        return cmd_mcp(argc - 2, argv + 2);
    if (cmd == "hook")
        return cmd_hook(argc - 2, argv + 2);
    if (cmd == "check-profile")
        return cmd_check_profile(argc - 2, argv + 2);
    if (cmd == "replay")
        return cmd_replay(argc - 2, argv + 2);
    std::cerr << "y-run: unknown command '" << cmd << "'. See `y-run --help`.\n";
    return kExitUsage;
}
