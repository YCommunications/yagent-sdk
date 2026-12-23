# y-run profiles

Profiles control terminal output, input and prompt cards. `yagent run`
selects a profile by program name. Interactive bash, zsh and fish use
`shell`; PowerShell and Command Prompt have their own profiles. Shell
scripts, `bash -c ...` and unknown programs use `generic`. Choose another
in **Remote Agents** or pass a profile name or JSON path to `--profile`.

## Built-in profiles

| Profile | For | Output on the phone | Cards | Files |
|---|---|---|---|---|
| `generic` | any other CLI | lines; screen snapshots for full-screen programs | yes/no prompts, passwords and short numbered lists | off |
| `shell` | `bash`, `zsh`, `python`, `psql` | lines, without the echo of your command or the shell prompt | yes/no prompts, passwords and numbered lists from the programs you run (never the shell's own prompt) | saved in the current directory; `/get FILE` |
| `cmd` | Windows Command Prompt | as `shell` | as `shell` | as `shell` |
| `powershell` | Windows PowerShell, `pwsh` | as `shell` | as `shell`, plus PowerShell confirmations (`[Y] Yes ...`) | as `shell` |
| `claude` | Claude Code | each answer as a message; the live screen with `/claude /screen` | permission prompts, edits and questions; `/stop` sends Esc | saved in a temp directory; the path is added to your prompt |
| `codex` | OpenAI Codex CLI | live screen and each answer as a message | command, edit, network and permission approvals, questions and menus. `/stop` sends Esc | as `claude` |
| `copilot` | GitHub Copilot CLI | live screen and each answer as a message | command and file approvals, choice and text questions. `/stop` sends Ctrl-C | as `claude` |
| `agy` | Google Antigravity CLI | live screen and each answer as a message | command, file and access approvals, choice and write-in questions. `/stop` sends Esc | as `claude` |
| `qwen` | Qwen Code | each answer as a message | question forms (one card per tab) and permission menus; `/stop` sends Esc | as `claude` |
| `opencode` | OpenCode | each answer as a message | Allow once / Allow always / Reject, and question dialogs; `/stop` sends Esc twice | as `claude` |
| `pi` | Pi | each answer as a message | none (Pi doesn't ask permission); `/stop` sends Esc | as `claude` |
| `crush` | Crush | each answer read from the screen once it settles | question forms, and Allow / Allow for Session / Deny; `/stop` sends Esc twice | as `claude` |
| `goose` | goose (`goose session`) | lines, answers included | tool approvals | as `claude` |
| `aider` | aider | lines, answers included (started with `--no-pretty`) | `(Y)es/(N)o/(D)on't ask again` questions | saved in a temp directory, added with `/read-only` |

The shell profiles (`generic`, `shell`, `cmd`, `powershell`) take one line
per message. The coding agents take multi-line prompts, typed as a single
prompt.

These profiles are built into `y-run` on macOS, Linux and Windows. On Windows,
Claude Code needs Git Bash for its hooks.

## Where y-run looks for a profile

`y-run` prints the profile it chose. It looks in this order:

1. an explicit path (`--profile ./mine.json`)
2. your own overrides, which upgrades never touch:
   - macOS: `~/Library/Application Support/com.ycomm.y-run/profiles/<name>.json`
   - Linux: `~/.config/y-run/profiles/<name>.json`
   - Windows: `%LOCALAPPDATA%\Y-agent\y-run\profiles\<name>.json`
3. `plugins/remote/profiles/` in the extracted SDK or source tree
4. the built-in copy

To customize a profile, copy it from this directory into your overrides
directory and edit the copy. Check it before you use it:

```sh
y-run check-profile ./mine.json
```

On macOS and Linux you can also test a profile against a recording of the
program. Use the `script` syntax for your platform:

```sh
# macOS
script -q session.raw claude
# Linux (util-linux)
script -q -c claude session.raw

y-run replay --profile ./mine.json --cols 120 --rows 40 session.raw
```

`replay` lists every card the profile would raise and the keys each answer
would type.

## Common customizations

**Hide a custom prompt** from the output of a CLI with its own prompt:

```json
{
    "line_output": {
        "strip_input_echo": true,
        "prompt_patterns": [
            "^ready\\([^)]+\\): $"
        ]
    }
}
```

**Turn more questions into cards.** Copy the profile you use (for a shell,
`shell.json`) into your overrides directory and add patterns under `asks`.
They are matched against the line the program is waiting on. `text` makes a
card that takes a typed answer. `secret` is for password prompts, and
`yes_no` for questions answered with Yes or No:

```json
{
    "asks": {
        "idle_ms": 1500,
        "parsers": ["line"],
        "text": {
            "patterns": [
                "^(enter|type|provide)\\b.*[:>]$",
                "\\[[^\\]]+\\]:$"
            ]
        }
    }
}
```

The first pattern matches `Enter your name:`, the second a question that shows
its default, such as `Region [us-east-1]:`. To accept the default, send
`/shell /return`. A pattern that is too broad also turns progress lines into
cards, so test it with `y-run replay` first.

**Redact matching terminal output** before it is sent to the phone:

```json
{
    "redact": [
        "sk-[A-Za-z0-9]{20,}",
        "password=\\S+"
    ]
}
```

Check your patterns carefully. They do not automatically redact arbitrary
questions or notifications sent with `yagent ask` or `yagent notify`.

**Trust a Windows TUI.** On Windows, a program that reads raw console input
without VT input mode looks like a password prompt to `y-run`, so text from
the phone is refused. After you have checked that the program really reads
its own input, list it:

```json
{
    "input": {
        "mode": "prompt",
        "raw_console_programs": [
            "goose"
        ]
    }
}
```

The exception applies only while that program is in the foreground. Ordinary
remote text is still refused at a hidden-input prompt from a separate program
it starts (`ssh`, `runas`), but raw `/keys` in `keys` mode bypass that check.
For a Python program, the process that reads the console is often `python`
itself. Listing `python` would also trust any `getpass()` in that interpreter,
so prefer the program's own executable when it has one.

## Profile reference (`y-run-profile/1`)

Unknown keys are rejected, including misspelled keys in nested objects.

### General

| Key | Type | Meaning |
|---|---|---|
| `schema` | string | Must be `"y-run-profile/1"`. |
| `name`, `version`, `description` | string | Shown at start and recorded in the audit log. |
| `tested_agents` | [string] | The program versions this profile was checked with. Informational only. |
| `os` | [string] | `macos`, `linux`, `windows`: the systems the profile is for. A built-in profile is picked for its program only on these, and the Console offers a profile only there. |
| `render` | string | `line` (mirror lines), `screen` (snapshots only) or `auto` (lines, switching to snapshots while the program redraws in place). |
| `live_screen` | bool | Whether the phone starts with the live screen on (default `true`; `claude`, `crush`, `opencode`, `pi` and `qwen`: `false`). |
| `interrupt` | string or [string] | What `/stop` sends: caret notation (`^C`), `\e` for Esc, or `\u0003` escapes. A list is sent one key at a time, 150 ms apart. |
| `redact` | [regex] | Matches in terminal output and screen text are replaced with `[redacted]`. |

### Input

| Key | Type | Meaning |
|---|---|---|
| `input.mode` | string | `line` (one line per message) or `prompt` (a multi-line message is typed as one prompt). |
| `input.submit` | string | Appended to every prompt, usually `"\r"`. |
| `input.submit_delay_ms` | int | Pause before the submit key. Full-screen programs always get at least 150 ms, so that text and Enter aren't read as one paste. |
| `input.paste` | bool | Sends a one-line message as a paste too, if the program accepts pastes (`codex`: on). Use it for a program that reads fast typing as a paste and adds a line break instead of submitting. |
| `input.ascii_punctuation` | bool | Turns curly quotes and dashes from phone keyboards back into ASCII (`shell`, `cmd`, `powershell`: on). |
| `input.raw_console_programs` | [string] | Windows only. Programs trusted to read raw console input (see above). |

### Line output

| Key | Type | Meaning |
|---|---|---|
| `line_output.strip_input_echo` | bool | Leaves out the terminal's echo of what you sent. |
| `line_output.prompt_patterns` | [regex] | Full-line patterns for idle prompts to leave out of replies. |
| `line_output.show_prompt` | bool | Ends each reply with the recognized prompt. |
| `line_output.show_prompt_if_empty` | bool | Sends the prompt only when a command printed nothing (`shell`: on). |
| `line_output.prompt_in_status` | bool | Shows the current prompt (user and folder) in the app's status bar (`shell`: on). |

### Cards (`asks`)

A detector is active only when its section is present.

| Key | Type | Meaning |
|---|---|---|
| `asks.parsers` | [string] | Screen parsers to try in order. Choose from `line`, `yes_no`, `menu`, `buttons`, `claude`, `codex`, `copilot`, `agy`, `opencode`, `crush`, `qwen`. |
| `asks.idle_ms` | int | How long a prompt must stay unchanged before its card is sent. |
| `asks.secret.patterns` | [regex] | Password prompts: a card whose answer is typed while the program hides its input, and is not shown again. A program that reads a whole line with the echo off gets one whatever its text. The patterns are for programs that read key by key (`sudo` showing `*`, a remote `sudo` over `ssh`). Case is ignored. `shell`, `generic`, `cmd`, `powershell`: on. |
| `asks.text.patterns` | [regex] | A match on the cursor row makes a card that takes a typed answer. Case is ignored. |
| `asks.yes_no.patterns` | [regex] | A match on the cursor row makes a Yes/No card. |
| `asks.yes_no.yes`, `.no` | string | The keys typed for each answer (default `y` and `n`). With the defaults, a prompt that spells out `yes/no` gets the whole word. |
| `asks.yes_no.letters` | bool | Every `(X)word` in the row becomes an option, answered by its letter. |
| `asks.yes_no.enter` | string | `auto` (Enter for line input, or when the program shows the key and keeps waiting) or `always`. |
| `asks.menu.question` | regex | A numbered menu becomes a card when a row above it matches (default: ends in `?`). |
| `asks.menu.cursor`, `.unselected` | [string] | The marks of the selected row and of the other rows. |
| `asks.menu.answer` | string | What picking option N types: `"{n}"`, `"{n}\r"` or `"arrows"` (the arrow keys to move there, then Enter). |
| `asks.menu.context_rows` | int | Rows of the dialog shown on the card. |
| `asks.menu.input_row` | regex | The program's input row. A menu above it is part of the conversation, not a prompt. |
| `asks.menu.text_option` | regex | The option that takes typed text. On a single-choice card it is **Other**: the answer picks it, waits for its field to open, then types the text there and submits it. |
| `asks.menu.checkbox` | object | Checkbox menus: `off`/`on` marks, `toggle` key and `submit` row. |
| `asks.buttons.sets` | [[string]] | Rows of buttons, left to right, such as `["Allow", "Deny"]`. |
| `asks.buttons.keys` | {label: keys} | A button's own key. Without one, the arrow keys move to the button, followed by Enter. |
| `asks.buttons.question`, `.context_rows` | regex, int | The dialog's question row, and the rows shown on the card. |
| `prompt_notice.enabled`, `.idle_ms`, `.patterns` | bool, int, [regex] | Sends an "input may be needed" notice when the last line matches and output is quiet. |

### Answers without a hook (`result`)

| Key | Type | Meaning |
|---|---|---|
| `result.idle_ms` | int | How long the screen must stay unchanged before the answer is sent (default 2000). |
| `result.input_row` | regex | The program's input row. The answer is the text between your prompt and this row. |
| `result.echo_row` | regex | How your prompt appears on the screen, if that isn't the input row. |
| `result.side_panel` | bool | Leaves out a side panel on wide terminals. |

### Launch rules (`launch`)

| Key | Type | Meaning |
|---|---|---|
| `launch.program`, `launch.args` | string, [string or object] | Arguments added when the program is started directly. `{y-run}` becomes the path of `y-run`. Use `{y-run:json}` for a quoted string inside an argument, as in Codex's TOML array. |
| `launch.env` | {name: value} | Environment variables set for the program. |
| `launch.files` | {key: {`name`, `text` \| `lines` \| `json`}} | Files written to a private directory for the run and removed afterwards. `name` is a file, or one folder and a file (`.agents/hooks.json`). `{file:KEY}` becomes the file's path. `{launch-dir}` becomes the directory's path. |
| `launch.hook` | bool | `false` when the arguments don't install an answer hook (`aider`). |

Launch rules aren't applied when the program is started through a shell
string such as `bash -c claude`.

### Files and limits

| Key | Type | Meaning |
|---|---|---|
| `multimedia.read` | bool | The program accepts files from the phone. |
| `multimedia.write` | bool | The phone may fetch files with `/get`. |
| `multimedia.dir` | string | Where files are saved: `cwd`, `tmp`, or a directory. |
| `multimedia.prompt` | string | What is typed after a file is saved. `{files}` is the saved paths and `{text}` is your message. |
| `multimedia.quote` | string | How `{files}` quotes a path with spaces or other special characters: `shell` (default) in single quotes, as a shell reads them; `double` in double quotes, with nothing escaped, for programs that split their own arguments that way (`aider`). |
| `limits.message_bytes` | int | Maximum message size (default 65536). A longer answer is split into parts; a longer output message leaves out its middle. |
| `limits.idle_flush_ms` | int | The quiet gap (default 3000): output is sent as one message once the program has printed nothing for this long, or when the shell prompt comes back. A shorter pause is part of the same message. |
| `limits.batch_max_ms` | int | How long one output message collects while the program keeps printing (default 5000). |
| `limits.message_lines` | int | Lines in one output message (default 500). Past it, or past `message_bytes`, the message keeps its first and last lines with one `[… N lines (size) omitted …]` line between. |
| `limits.prompt_budget_bytes` | int | Output sent after each input (default 524288). Past it, a program that keeps printing gets its next message only when it pauses. |
| `limits.messages_per_minute` | int | Output pacing (default 30). A message that waits keeps collecting. |
| `limits.screen_lines`, `limits.snapshot_interval_ms` | int | Snapshot height, and the minimum time between snapshot updates (default 3000). |

## Answer hooks

A program that can run a command when it finishes a turn hands its answer to
`y-run hook`. The phone then gets the complete answer as markdown:

```sh
y-run hook --text FIELD [--error FIELD]... [--when FIELD=VALUE]... [--skip-prefix FIELD=PREFIX]... [JSON]
```

The event is read from the JSON argument, or from stdin if there is no
argument. `--text` names the field that holds the answer. Dotted paths can
include array indexes starting at zero. Every `--when` must match and any
matching `--skip-prefix` suppresses the event. The Claude profile runs

```sh
${YRUN_BIN:-y-run} hook --text last_assistant_message --error error --error error_details
```

`qwen` installs its hook through a settings file, `opencode` through a
plugin, and `pi` through an extension. Each is written for the run and
removed afterwards. Your own settings still apply.

### Codex CLI

Start a local interactive session with
`yagent run --name codex --sessions ID -- codex` or resume one with
`yagent run --name codex --sessions ID -- codex resume --last`, where `ID` is
your phone's session from `yagent session list`. The profile passes `-c notify=…`
to Codex for the lifetime of the run. It leaves the settings file and
approval policy untouched. Codex sends the final text as a command argument.
Very long events can exceed the host's argument limit. The live screen
starts visible because Codex can report errors only in the terminal.

Codex also sends completion events when it generates chat titles. The
profile filters these by the prefix of `input-messages.0`. An explicit
`-c notify=…` later on the command line replaces the profile's notifier.

Some models ask questions without waiting for the answer. Codex prints them
above its input box and reads the answer from your next message. The phone gets
a card for each question in turn. After the last one, all answers are sent to
Codex as one message. You can also reply with a message of your own, which
closes the cards. Only questions visible on the computer's screen get cards, so
use a tall terminal window if Codex asks several at once.

Codex's own menus also become cards, such as the offer to switch models near a
usage limit, **Implement this plan?** and `/model`. Menus about trust or hooks
need local review.

Each numbered choice sends a single digit. For a note on the highlighted
choice, send `/codex /tab` then the note as a message. A clipped approval
or missing target gets an input notice. Review the full action locally.

### GitHub Copilot CLI

Start with `yagent run --name copilot --sessions ID -- copilot` or continue a
local session with `yagent run --name copilot --sessions ID -- copilot --continue`,
where `ID` is your phone's session from `yagent session list`. The profile
passes a temporary plugin
directory with `--plugin-dir`. Its `agentStop` hook runs `y-run hook --copilot`.
Copilot supplies the path of its local transcript. The hook checks the session
and event timestamp, then forwards only the completed turn's final assistant
message. If hooks are disabled or the log is unavailable, read the response
on the live screen. The profile leaves saved settings and permissions alone.

Approvals use a digit for Yes and Esc to reject and stop. Questions use the
arrow keys and Enter. For **Other**, Y Remote waits for the text field before
typing the answer. Folder trust, setup and paged previews need local review.

### Google Antigravity CLI

Start with `yagent run --name agy --sessions ID -- agy` or continue with
`yagent run --name agy --sessions ID -- agy --continue`, where `ID` is your
phone's session from `yagent session list`. The profile adds `--no-server` and
`--add-dir` with a temporary folder that holds its hooks, so that folder is
part of the workspace during the run. Your saved settings, hooks and
permissions stay as they are. Antigravity gives the hook the path of its local
transcript, and `y-run hook --agy` forwards only the completed turn's final
reply. `y-run hook --agy-step`, run before each model call, notes the step it
starts at, so an earlier reply is never taken for this turn's. If hooks are blocked or the transcript is unavailable, read the
response on the live screen.

A digit answers an approval or a question. In a question that allows several
options, digits toggle them and Enter submits. **Write-in...** takes typed text.
Once its field is open on the computer, only text can answer. The card for a
long file shows part of it and how many lines are left out. A shortened
command ("⋯ (44 lines hidden)"), folder trust and menus such as `/model` need
local review.

## Adding a screen parser

Full-screen programs each draw their prompts differently. To support a new
one, add a parser:

1. Add `src/parsers/<name>.cpp` with a `PromptParser` subclass, and a
   `register_<name>_parser()` function in namespace `yrun`. Return a
   `DetectedPrompt` when the screen shows the program asking something. Use
   `parse_menu`, `parse_buttons` or `parse_yes_no` for the parts that the
   shared readers already handle.
2. Re-run CMake. It finds the new file automatically.
3. Use it in a profile: `"asks": { "parsers": ["<name>"] }`.

`src/parsers/claude.cpp` and `src/parsers/opencode.cpp` are good examples.

## Running the coding agents locally

These examples use a local model endpoint. Configure the program's provider
before wrapping it with Y Remote. Use the settings supported by your
installed version.

| Program | Local model | Turn off telemetry and updates |
|---|---|---|
| `pi` | a provider in `~/.pi/agent/models.json` with `"api": "openai-completions"` | `PI_OFFLINE=1`, `PI_TELEMETRY=0` |
| `aider` | `--model openai/<name> --openai-api-base http://localhost:8080/v1 --openai-api-key x` | `--analytics-disable --no-check-update` |
| `goose` | `GOOSE_PROVIDER: openai`, `OPENAI_HOST`, `OPENAI_BASE_PATH` in `~/.config/goose/config.yaml` | `GOOSE_TELEMETRY_ENABLED: false` |
| `crush` | an `openai-compat` provider in `~/.config/crush/crush.json` | `CRUSH_DISABLE_METRICS=1`, `CRUSH_DISABLE_PROVIDER_AUTO_UPDATE=1` |
| `opencode` | an `@ai-sdk/openai-compatible` provider in `opencode.json` | `"autoupdate": false`, `"share": "disabled"` |
| `qwen` | `OPENAI_BASE_URL`, `OPENAI_MODEL`, any `OPENAI_API_KEY` | `privacy.usageStatisticsEnabled: false`, `telemetry.enabled: false` |

`y-run` starts each program with your own configuration, and adds only what
its answer hook needs.

## Support

Feedback and issues: support@y-communications.com.
