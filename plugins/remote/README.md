# Y Remote (`y-run`) plugin

Y Remote wraps a terminal program so you can see output, send input and
answer prompts from Y Communicator over an encrypted session. The SDK
includes `y-run` and its [editable C++ source](#building-from-source)
in `plugins/remote/`.

## Quick start

After [pairing a phone](../../README.md#get-started), choose **Connect a
shell** or open **Remote Agents** and select a program and session. The
Console shows the `yagent run` command and can open it in a terminal.

From a terminal:

```sh
# a shell you drive from the phone, where it is /zsh
yagent run --name zsh --sessions ID -- zsh

# Claude Code: permission prompts become cards, each answer arrives as a message
yagent run --name claude --sessions ID -- claude

# OpenAI Codex CLI, from the project's directory
yagent run --name codex --sessions ID -- codex

# GitHub Copilot CLI, from the project's directory
yagent run --name copilot --sessions ID -- copilot

# Google Antigravity CLI, from the project's directory
yagent run --name agy --sessions ID -- agy

# a program you watch and approve, but can't type into
yagent run --name builder --sessions ID --mode approve -- python3 my_agent.py
```

On Windows (Command Prompt or PowerShell):

```powershell
yagent run --name powershell --sessions ID -- powershell
yagent run --name cmd --sessions ID -- cmd
```

Replace `ID` with your phone's session ID from `yagent session list`.

`yagent run` fills in what you leave out:

- **The session.** The only active paired session is selected if the peer
  registered for iOS or Android push. Otherwise, choose with
  `--sessions ID[,ID]`, using IDs or unique prefixes from `yagent session
  list`. Only the sessions you choose can use the wrapped program.
- **The profile.** The one for the program: `shell` for bash, zsh, fish and
  other shells you type into, `powershell` and `cmd` on Windows, and the
  coding agents' own (`claude`, `codex`, `copilot`, `agy`, `aider`, `goose`, `crush`, `opencode`,
  `qwen`, `pi`). Any other program gets `generic`, and so does a shell that
  runs a command or a script (`bash -c ...`, `bash build.sh`). `--profile`
  chooses another.
- **The name.** `shell` for a shell you type into, else the program's name.
  The phone uses it as `/<name>`; `--name` sets your own.

## On the phone

The agent answers to `/<name>`. The examples below use the name `shell`.
When it is the only agent in the chat and no plugin is bound to it, plain
text goes to it without the `/shell` prefix.

| Send | Effect |
|---|---|
| plain text | Typed into the program, followed by Enter. |
| `/bind shell`, `/unbind` | Points plain text and key commands such as `/return` at `shell`, or releases them. You only need this when the LLM bridge or another agent shares the session. |
| `/agents` | Lists the agents in the chat and marks the one that receives plain text. |
| `/shell /screen [show\|hide]` | Turns the live screen on or off. `/screen` on its own toggles it. |
| `/shell /stop` | Interrupts the program (Ctrl+C, or whatever the profile uses). |
| `/shell /kill` | Ends the program and everything it started. Needs `--allow-kill`. |
| `/shell /esc`, `/return`, `/tab`, `/up`, `/down`, `/left`, `/right` | Sends that key. |
| `/shell /ctrl c`, `/alt b`, `/shift tab` | Sends a key with a modifier. |
| `/shell /answer <id> --select 2` | Answers a card. Usually you just tap the card instead. |
| a file or a picture | Saved for the program (see [Files](#files)). |
| `/shell /get FILE` | Sends a file back (shell profiles). |
| `/shell /status`, `/shell /help` | Shows the run's status, or the agent's help. |
| `/shell /resume` | Accepts input again after "input paused" (for example, after the daemon restarted). Messages that were refused are not re-sent. |
| `/shell /mycommand` | Sends the program's own `/mycommand` through as typed. |

**Keys and text in one message.** A message that starts with a key is read as
a sequence of keys and text, sent in order: `\esc :q! \return` quits vi. Write
keys as `\key` or `/key`. Modifiers can be chained, as in `\ctrl+alt+x`.

Phone keyboards' smart punctuation is understood. `-select` works as
`--select`, and commands are not case-sensitive, so `/Bind Sh` works too.

**Input goes only to the run you meant.** A message is typed into a program
only if it was written after that run started. Messages that were waiting
from an earlier run are refused, with the reason. Reply to one of the run's
messages to be explicit.

## Modes

You set the mode on the computer with `--mode`. The phone can't change it.

| Mode | The phone may |
|---|---|
| `mirror` | see the output and the screen |
| `approve` | also answer cards and use `/stop` |
| `prompt` (the default) | also type text, send keys and files, and use `/get` |
| `keys` | also send raw key sequences with `/keys` |

**In `prompt` or `keys` mode, a paired phone can issue commands as your local
user through a shell, REPL or agent with shell access.** Pair devices you
trust and choose the control level on the host.

## Safety rules

- **Local typing takes priority over text.** For 3 seconds after you type on
  the computer, text from the phone is refused with "busy". Control keys and
  raw `/keys` are still allowed.
- **Passwords have their own card.** When a program hides its input (`sudo`,
  `ssh`, `read -s`), ordinary text from the phone is refused, so a chat message
  is never typed as a password. The `shell`, `generic`, `cmd` and `powershell`
  profiles send a card instead. Its answer is typed into the prompt and is not
  logged or sent back to the phone. The masked field saves only bullets in
  chat history. Older clients and manually typed commands may keep the
  password in history. For an empty answer, send `/shell /return`.
  Raw `/keys` in `keys` mode can bypass this check.
- **Menus are protected.** While a menu that the profile recognizes is open,
  plain text is refused, because a digit would pick an option. Answer the
  card, or use keys.
- **Output is limited.** Each burst of output is one message, sent when the
  program pauses for 3 s, when the shell prompt comes back, or after 5 s of
  continuous output. A message longer than 500 lines or 64 KB keeps its first
  and last lines and leaves out the middle. After 512 KB of output for one
  input, a program that keeps printing gets no more messages until it
  pauses. Output is paced at 30 messages per minute. These are the defaults;
  a [profile](profiles/README.md#files-and-limits) can change them. Routine
  output never pushes a notification, but questions and the end of a run do.
  Use `--redact REGEX` to hide patterns before they leave the computer.
- **Terminal output is untrusted.** Escape sequences (window titles, clipboard
  and hyperlink controls) never leave the computer.
- **Everything is audited.** Each agent keeps an audit log of every action.
  The log doesn't contain the text itself.

## Cards

A profile can turn prompts on the screen into **cards** on the phone. This
works for yes/no questions (`[y/N]`, `(yes/no)`, `y/n`), password prompts,
numbered menus, and the permission prompts and question forms of supported
coding agents. A profile can add [other questions](profiles/README.md#common-customizations),
such as `Enter your name:`. A card appears once the prompt has
been stable for a moment. When you answer, `y-run` first checks that the same
prompt is still on screen. If it isn't, the card is withdrawn. Cards that are
guessed from the screen are labelled as such.

For exact questions, have your script call `yagent ask` instead.

## Exact questions: `yagent ask` and `yagent notify`

To send a question or notification by hand, use **Ask & Notify** in the
Console. In a script, use the CLI.

```sh
yagent ask "Deploy to staging?"                                  # Approve / Deny
yagent ask "Which database?" --kind choice --option pg=Postgres --option sqlite=SQLite
yagent ask "Release notes?" --kind text --timeout 600
yagent ask "Release?" --field version --field replicas:integer=3 --field env:staging\|prod
yagent ask "Access for user 42?" --subject user-42               # a newer ask replaces the open card
yagent notify "Backup done" --priority low                       # no push notification
```

Inside a wrapped program, `yagent ask` finds its wrapper automatically.
Elsewhere, use `--agent NAME` to target a running agent. You can keep an agent
running for scheduled jobs with `yagent run --name NAME --sessions IDS --no-child`.
For a single question, add `--sessions IDS` to let the CLI start a temporary
agent if needed. Use `--one-off` to require a temporary agent on the connected
daemon. The name must be unused on that daemon.

The command prints one JSON result:

```json
{
    "status": "answered",
    "ask_id": "yremote_R7K4Q9",
    "selected": [
        "approve"
    ],
    "fields": {
        "version": "1.4.2",
        "replicas": 3,
        "env": "prod"
    },
    "session_id": "…"
}
```

| Exit code | Meaning |
|---|---|
| 0 | Answered. **This includes "Deny". Exit code 0 never means "approved": read `selected`.** |
| 2 | Timed out (at most 2 hours). |
| 3 | The agent has no session. |
| 4 | Cancelled: the wrapper stopped, or a newer ask with the same `--subject` replaced this one. |
| 5 | No agent was available, or the daemon isn't running. |
| 64 | Bad arguments. |

**Typed fields:** `--field KEY[:TYPE][=DEFAULT]`. `TYPE` is `string`,
`integer`, `number`, `boolean`, or a list of choices such as `a|b|c`. A field
is optional if it has a default or if its key ends in `?`. Every value is
checked before the answer is accepted. `examples/remote-agent/` has a complete
example.

## Any MCP client: `yagent mcp`

`yagent mcp` is an MCP server on standard input and output. It gives any MCP
client a way to reach your phone, even one that `yagent run` didn't start.

The Y-Agent Console adds and removes it for Claude Code, Codex, GitHub Copilot,
Antigravity and Qwen Code: open **Ask & Notify** and click **Connect**. By hand:

```sh
claude mcp add --scope user yagent -- yagent mcp --wait 1500     # Claude Code
codex mcp add yagent -- yagent mcp                               # OpenAI Codex
```

Clients that use a JSON configuration usually take this form:

```json
{
    "mcpServers": {
        "yagent": { "command": "yagent", "args": ["mcp"] }
    }
}
```

If the client doesn't find `yagent`, give its full path. Some clients pass only
part of your environment to a server. If the tools report that there is no
`yagentd` socket, set `YAGENT_SOCKET` in the client's configuration. On Linux,
for example: `codex mcp add yagent --env
YAGENT_SOCKET=/run/yagentd/yagentd.sock -- yagent mcp`.

| Tool | What it does |
|---|---|
| `ask_human` | Asks a question on the phone and returns the answer: Approve / Deny, a choice, text, or typed fields. |
| `notify_human` | Sends a message to the phone. |

| Option | Meaning |
|---|---|
| `--sessions IDS` | The phones to reach. The default is your only paired phone; with more than one, this is required. |
| `--agent NAME` | The name shown on the phone, `mcp` by default. While one request is open, others appear as `NAME-2`, `NAME-3` and so on. |
| `--wait SECONDS` | How long one tool call waits, 50 by default. Keep it below the client's own tool timeout. |

- **Long questions.** A question stays on the phone for up to 2 hours, but many
  clients end a tool call much sooner. After `--wait` seconds, `ask_human`
  returns `"status": "pending"` with a `request_id`, and the agent calls it
  again with that id to keep waiting.
- **Only `"approved": true` is permission.** A timeout, a cancelled call, a
  stopped daemon or any other error returns `"approved": false`.
- **Questions don't outlive the client.** When it cancels the call or exits, the
  question is withdrawn from the phone.
- **The agent decides when to ask.** These tools don't replace the client's own
  permission prompts. To get those as cards, start the program with
  `yagent run`.

Inside a program started with `yagent run`, requests go through that run and its
phones, unless you set `--agent` or `--sessions`. Once that run has ended, they
fail as `unavailable` and never go to another agent or phone.

## Files

| Profile | Attach a file on the phone | `/get FILE` |
|---|---|---|
| `shell`, `cmd`, `powershell` | Saved in the shell's current directory. | Yes. Paths are relative to the current directory. |
| coding agents | Saved in a private temp directory. The path is added to your message, so you can ask about the file. | No |
| `generic` | Off | Off |

Existing files are never overwritten: `name (2).ext` is used instead. Files
can be up to 10 MB in either direction with Y Communicator Pro, or 1 MB on
the free tier.

## Profiles

A profile tells `y-run` how to read a program's screen and pass input.
`yagent run` uses the profile made for the program it starts (see
[Quick start](#quick-start)), else `generic`. Choose another in the Console,
or pass a profile name or JSON path with `--profile`. See the [profiles reference](profiles/README.md)
for the built-in profiles and customization.

For coding agents that support it, the profile installs a hook for the run.
Each finished answer then arrives as a complete markdown message. Agents
without such a hook (aider, goose, crush) send their terminal output or the
settled screen instead.

**Notes on specific agents:**

- **Codex CLI** (`codex`). Sign in and review folder trust locally first.
  The phone gets cards for questions, menus and recognized command, edit,
  network and permission approvals. When Codex asks several questions at once,
  answer their cards one after another. All answers are sent together. Check
  the scope of each choice. Some choices grant access beyond the current
  action. The live screen starts
  visible so you can inspect edit previews and errors. Send `/codex /screen hide`
  to hide it or `/codex /stop` to send Esc. When Codex hides part
  of a command, review it on the computer. The profile overrides Codex's
  `notify` command for this run only. Use `--profile generic` to keep your
  usual notifier. Batch commands such as `codex exec` use `generic` automatically.
- **GitHub Copilot CLI** (`copilot`). Run `copilot` in the project folder on
  the computer first. Sign in and review folder trust and terminal setup.
  On the phone, command and file approvals show the preview. Choose **Yes**
  for one action. Some choices also grant future access. Review paged
  previews on the computer. Copilot's questions accept selections and
  typed answers. A question that allows several options takes them in one
  reply. The live screen starts visible, including when hooks are
  disabled. Send `/copilot /screen hide` to hide it and `/copilot /stop` to
  interrupt a turn. Batch prompts (`copilot -p`) use `generic`.
- **Google Antigravity CLI** (`agy`). Run `agy` in the project folder on the
  computer first. Sign in and review folder trust. Command, file and access
  approvals show the preview. Some choices also grant future access. The card
  for a long file shows part of it and how many lines are left out. When
  Antigravity shortens a long command, review it on the computer.
  In its default Auto mode it makes edits and runs safe commands without
  asking. The live screen starts visible. Send `/agy /screen hide` to hide it
  and `/agy /stop` to interrupt a turn. Headless prompts (`agy -p`),
  `--server`, `--remote-agent` and subcommands use `generic`.
- **aider** starts with `--no-pretty`, so its output is plain text. It edits
  files without asking, and `/aider /undo` reverts an edit.
- **Crush** has no answer hook, so each answer is read from the visible
  screen. A long answer arrives as its last part. Use `/crush /screen show`
  to follow along.

## Windows

`y-run.exe` behaves as it does on macOS and Linux. The differences:

- **Profiles.** Use `cmd` for the Command Prompt and `powershell` for Windows
  PowerShell or `pwsh`. The `claude` profile needs Git Bash, which Claude Code
  uses to run hooks.
- **Hidden input.** Text from the phone is refused while the console echoes
  nothing and doesn't take VT input. This covers `Read-Host -AsSecureString`,
  `Get-Credential`, Python's `getpass` and `runas`, and also `pause` and
  `choice`, which read single keys. A prompt that names a password gets a card
  at once. Any other gets one when you send text to it. To trust a TUI that reads raw console input, see
  `profiles/README.md`.
- **`/kill`** closes the console, then ends the whole process tree 3 seconds
  later.
- **Locations.** Logs and audit trails are in
  `%LOCALAPPDATA%\Y-agent\y-run\logs\` (on macOS
  `~/Library/Logs/com.ycomm.y-run/`, on Linux `~/.local/state/y-run/`).
  Profile overrides are in `%LOCALAPPDATA%\Y-agent\y-run\profiles\`.
- `yagent ask` from an elevated prompt can't reach a `y-run` that was started
  from an ordinary prompt, and the other way round. Only processes of the same
  account can connect.
- **A standing agent.** Windows PowerShell has no `&` to run a command in the
  background. Start a `--no-child` agent in a window of its own, for example
  `start yagent run --name ops --sessions ID --no-child` from Command
  Prompt. `examples/remote-agent/nightly.ps1` reports to it from a scheduled
  task.
- **No boot service.** `scripts/install-remote.sh` (below) is Linux only.

## Run at boot (Linux)

`scripts/install-remote.sh` turns one `yagent run` into a systemd service,
`y-run-<name>`:

```sh
sudo plugins/remote/scripts/install-remote.sh --system      # a shell; it asks which session to use
sudo plugins/remote/scripts/install-remote.sh --system --name claude --profile claude --new-session -- claude
sudo plugins/remote/scripts/install-remote.sh --system --uninstall --name claude
```

The agent runs as the same account as `yagentd`. It restarts 5 seconds after
its program exits, so typing `exit` from the phone gives you a fresh shell. A
session paired by this script lasts one year.

## Building from source

`y-run` needs only a C++20 compiler and CMake. There are no downloads, so it
builds from the SDK package alone:

```sh
cmake -S plugins/remote -B plugins/remote/build && cmake --build plugins/remote/build
ctest --test-dir plugins/remote/build --output-on-failure
```

```powershell
# Windows: builds, tests, and puts y-run.exe in plugins\remote\build\
plugins\build.bat --only remote
```

`yagent run` looks for `y-run` in this order, and prints which one it uses:
`--y-run PATH` or `$YRUN_BIN`, then your local build, then the packaged
binary next to `yagent`.

## Support

Feedback and issues: support@y-communications.com.
