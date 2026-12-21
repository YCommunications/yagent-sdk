# y-echo — Y Agent example plugin

Reference implementation of the Y Agent plugin protocol (v1). When you send
`/echo <text>` from a paired peer, the plugin replies with `<text>`. The
file you want to read is `echo.py` — top to bottom is the whole wire
contract.

Copy this folder to start a plugin of your own in Python. For C++, start with
`plugins/template/`.

## What's here

| File          | Purpose                                                              |
|---------------|----------------------------------------------------------------------|
| `echo.py`     | The plugin. ~600 lines, no `pip` dependencies, just stock Python 3.9+. |
| `register.sh` | One-shot provisioning. Mints a token via `yagent plugin register`, writes the plugin's local config file, prints next-step commands. |
| `register.ps1` | The same for Windows (PowerShell 5.1+; in the Windows package). |
| `README.md`   | This file.                                                            |

## Prerequisites

* `yagentd` is running.
* `yagent` CLI on `PATH` (the SDK installer puts it in `~/.local/bin` on
  macOS and `/usr/local/bin` on Linux). Override with `YAGENT=/path/to/yagent`.
* Python ≥ 3.9.

## Quick start

```bash
cd plugins/echo

# 1. Provision the plugin (mints token, writes config, prints next steps).
./register.sh

# 2. Start the plugin (foreground).
python3 echo.py

# In another terminal — pair a phone if you haven't already:
yagent session new --name "phone"
# (scan the QR with your paired peer)
```

Then **from the paired peer**, type:

| You type           | What happens                                              |
|--------------------|-----------------------------------------------------------|
| `/skills`          | Lists built-in skills + `/echo` while `y-echo` is online. |
| `/bind echo`       | Adds a scoped binding so `/echo …` on this session routes to `y-echo`. |
| `/echo hello!`     | The plugin replies `hello!`.                              |
| `/unbind`          | Removes the scoped bindings this session added.           |

`./register.sh --run` does the provisioning step AND launches the plugin
in the foreground in one go.

On Linux, against the daemon the SDK installer set up, give the plugin that
daemon's socket: `python3 echo.py --socket /run/yagentd/yagentd-plugins.sock`
(or export `YAGENTD_PLUGIN_SOCKET`). On macOS the default already matches.

## Windows

`echo.py` runs unchanged on Windows 10 (22H2) / 11 with any Python 3.9+
(python.org, `winget`, or the `py` launcher). The daemon's plugin socket is a
Unix-domain socket there too; Python's `socket` module does not expose
`AF_UNIX` on Windows, so `unix_connect()` makes that one call through Winsock
(`ctypes`) — still no `pip` dependencies. From PowerShell:

```powershell
cd plugins\echo

# 1. Provision (mints the token, writes the config, prints next steps).
powershell -ExecutionPolicy Bypass -File register.ps1

# 2. Start the plugin (foreground; Ctrl+C stops it).
py -3 echo.py
```

`register.ps1 -Run` does both. It finds `yagent.exe` on `PATH` or in the
package's `bin\` (`-Yagent <path>` overrides), and writes the config to
`%LOCALAPPDATA%\Y-agent\y-echo\config.json`.

Against a daemon you started by hand, nothing else is needed: both sides
default to `%LOCALAPPDATA%\Y-agent\run\`. Against the daemon installed as a
**service**, also give the plugin its socket — `register.ps1` stores it in
the config:

```powershell
powershell -ExecutionPolicy Bypass -File register.ps1 `
    -Socket "$env:ProgramData\Y-agent\run\yagentd\plugins\yagentd-plugins.sock"
```

The plugin runs as you, so your account needs connect access to that
socket's directory. The daemon's installer grants it to the installing user;
for another account, see `Grant-ConnectAccess` in `agent\scripts\_common.ps1` (in the Windows package).

## How peer-side `/bind` and `/unbind` work

These are built into the daemon (not part of any plugin). From the paired
peer:

```
/bind <skill>     # add a scoped binding (plugin = whoever globally owns <skill>)
/bind             # remove the scoped bindings added from the phone
/unbind <skill>   # remove a specific scoped binding
/unbind           # same as `/bind` with no args
```

A peer may only add and remove **scoped** bindings. A primary binding set by
the operator (`yagent session bind <id> <plugin>` with no `--skill`) survives
`/bind` and `/unbind` — otherwise a peer could tear down the wiring the
operator installed.

The same operations are available from the daemon side via
`yagent session bind <session-id> <plugin-id> [--skill <name>]` and
`yagent session unbind ...`. Either surface mutates the same persisted
state.

`/bind` always picks the globally-registered owner of the named skill —
if the user's phone says `/bind echo`, the daemon looks up "echo" in the
plugin registry, finds it belongs to `y-echo`, and adds a scoped binding
`(plugin=y-echo, skill=echo)`. If no plugin owns that name, `/bind` selects the
Y Remote agent of that name, or replies with an error if there is none.

## Configuration

`register.sh` writes the plugin's config to:

* **macOS** — `~/Library/Application Support/com.ycomm.y-echo/config.json`
* **Linux** — `${XDG_CONFIG_HOME:-~/.config}/y-echo/config.json`
* **Windows** — `%LOCALAPPDATA%\Y-agent\y-echo\config.json` (`register.ps1`)

Format:

```json
{
    "id": "y-echo",
    "token": "BASE64_32_BYTES"
}
```

Mode `0600`. `echo.py` looks here by default; pass `--config <path>` to
override, or `--token <token>` / `--socket <path>` to bypass the file
entirely.

To rotate the token (closes any live conn so the plugin must reconnect
with the new secret):

```bash
yagent plugin token rotate y-echo
./register.sh   # rewrites config.json with the new token
```

On Windows, re-run `register.ps1` (with the same `-Socket` as before) instead
of `./register.sh`.

To forget the plugin entirely:

```bash
yagent plugin unregister y-echo
```

## Daemon-side inspection

```bash
yagent plugin list           # see y-echo's status (online / offline)
yagent plugin show y-echo    # detail: skills, pending deliveries, bound sessions
yagent skills                # see /echo listed under "external"
yagent session show <sid>    # see the bindings on a session
```

## Writing your own plugin

Copy this folder to `plugins/<your-plugin>/`. Then:

1. Pick a unique `plugin_id` (e.g. `y-translate`).
2. Replace `skill_echo()` with your handler(s). Each handler takes the
   decoded `Deliver` payload (a dict) and returns a string body.
3. Update the `skill_handlers={"echo": skill_echo}` map at the bottom of
   `main()` with your skill name(s).
4. Update `PLUGIN_ID` and `PLUGIN_SKILL` at the top of `register.sh`.
5. Update the config-path comment in `register.sh` if you change the
   `com.ycomm.<id>` subdirectory.
6. Run `./register.sh` from your folder. Done.

On Windows, make the same changes to `$PluginId` and `$PluginSkill` at the
top of `register.ps1` (its config goes to
`%LOCALAPPDATA%\Y-agent\<id>\config.json`) and run that instead.

The bits you do **not** need to change for typical plugins: the CBOR
codec, the `PluginClient` class (Register / Heartbeat / read loop /
reconnect / backoff), or the `Deliver` → `ReplyText` plumbing.

For deeper wire-format detail, see:

* `sdk/cpp/include/agent/plugin_proto.h` in the SDK package - every kind +
  payload struct. Its neighbours `plugin_ipc.h` (framing) and `plugin_util.h` (base64, SSE) are
  the C++ SDK's other two headers; `echo.py` reimplements the framing in
  Python, so it needs no SDK package of its own.
* `PLUGIN_PROTOCOL.md` (in the package's `docs/`) - wire protocol spec
* `PLUGIN_SDK.md` (in the package's `docs/`) - SDK API guide and package layout
