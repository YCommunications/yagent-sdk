# y-template — C++ plugin skeleton

The smallest viable C++ plugin for the Y Agent daemon. Connects to the
daemon's plugin socket, registers one skill (`/skeleton`), and echoes the
peer's args back as a reply.

It's a hello-world for the wire protocol — fork it, rename it, replace one
function, and you have a working plugin.

## Layout

```
template/
├── CMakeLists.txt          # finds the shared C++ SDK
├── README.md
├── register.sh             # mints a token and prints the run command (macOS, Linux)
└── src/
    └── main.cpp            # end-to-end plugin loop
```

The template owns exactly one file: `src/main.cpp`. Everything under it comes
from the shared C++ SDK, in `sdk/cpp/{include,src}/` of the SDK package:

| Header | What the template gets from it |
|--------|-------------------------------|
| `<agent/plugin_proto.h>` | Every Kind, every payload struct, `encode`/`decode`. |
| `<agent/plugin_ipc.h>` | The socket (`connect_unix`, `set_recv_timeout`, `close_socket`), `[u32 BE length][CBOR]` framing, `FrameReader`, `disable_sigpipe`, `default_socket_path`. |
| `<agent/plugin_util.h>` | The stop request (`install_stop_handlers`, `stop_requested`); base64, SSE and the other operating-system helpers — available to your fork. |

Those headers are also what makes `main.cpp` the same file on macOS, Linux
and Windows: it has no `#ifdef` and no system socket header of its own. Keep
your fork that way and it stays portable.

The template's `CMakeLists.txt` finds the SDK in the package. If you move your
fork out of it, pass `-DPLUGIN_SDK_DIR=/abs/path/to/sdk/cpp`. **Do not write
your own framing:** the daemon uses the same code, which also handles a read
timeout that lands mid-frame.

`main.cpp` is structured as six self-contained sections; reading it
top-to-bottom takes about five minutes.

## Build

```bash
cd plugins/template
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Produces `build/y-template`. The SDK package also ships a prebuilt
`bin/y-template` at its top level, so you can run the template before building
anything; `register.sh` prefers `build/` when it exists and falls back to the
package's `bin/`.

## Provision + run

The daemon must be running first (`install.py` in the SDK package installs
it).

```bash
# Mint a token; capture it from the "Token" section of the output.
yagent plugin register y-template --desc "minimal plugin"

# Run the plugin against the printed token.
./build/y-template --token <base64-token>     # or ../../bin/y-template in the SDK package
```

Or use the helper:

```bash
./register.sh --run
```

`register.sh` mints the token, writes it under
`~/Library/Application Support/com.ycomm.y-template/config.json` (macOS) or
`$XDG_CONFIG_HOME/y-template/config.json` (Linux), and either prints the
run command (default) or execs the binary (`--run`).

On Linux, against the daemon the SDK installer set up, export the plugin
socket first (`register.sh` and the binary both read it), or pass the binary
`--socket /run/yagentd/yagentd-plugins.sock`. On macOS the default already
matches.

```bash
export YAGENTD_PLUGIN_SOCKET=/run/yagentd/yagentd-plugins.sock   # Linux only
```

The daemon routes a skill only to a plugin bound to the session. Bind it from
the phone by sending `/bind skeleton`, or from a terminal:

```bash
yagent session bind <session-id> y-template
```

Then send `/skeleton hello` from the paired phone — the plugin replies `hello`.
Type `/skills` to see the skill in the daemon's published list.

## Windows

The same source builds with Visual Studio's C++ tools (the "Desktop development
with C++" workload brings CMake) and nothing else: the SDK needs only Win32
system libraries. From any prompt with `cmake` on `PATH` — a "Developer
PowerShell for VS" has it:

```powershell
cmake -S . -B build -A x64                 # -A ARM64 for an arm64 binary
cmake --build build --config Release       # -> build\Release\y-template.exe
```

Or run `plugins\build.bat --only template` from the package root. It builds
for this PC's architecture (`--arch` picks the other one) and puts the
program in `build\y-template.exe`.

A release archive ships it prebuilt as `bin\y-template.exe`. There is no
`register.sh` on Windows; the two commands are:

```powershell
yagent plugin register y-template --desc "minimal plugin"    # prints the token, once
build\Release\y-template.exe --token <base64-token>
```

Against a daemon installed as a **service**, also name its plugin socket —
`--socket "$env:ProgramData\Y-agent\run\yagentd\plugins\yagentd-plugins.sock"`:
without it the plugin looks for a daemon you started by hand, under
`%LOCALAPPDATA%\Y-agent\run`.

What `CMakeLists.txt` adds on Windows, and your fork should keep: the static
C runtime (the `.exe` needs no redistributable), the system libraries
`ws2_32` / `bcrypt` / `advapi32`, and a manifest that makes UTF-8 the process
code page. Ctrl+C, closing the console and a service stop all arrive as
`util::stop_requested()`. To run your plugin as a Windows service, see
`util::run_service` and `util::redirect_output_to_logs` in
`<agent/plugin_util.h>`.

## What to change

1. **Plugin id + skill name** — edit the defaults in `Config` at the top
   of `main.cpp` (search for `plugin_id` / `skill_name`).
2. **Skill logic** — replace the body of `handle_skill()`. It's a free
   function that takes a `DeliverEvent` and returns a `std::string` —
   that string becomes the `ReplyText.text` sent to the peer.
3. **Multiple skills** — extend `skill_descriptors()` to publish more
   names, then branch on `d.command_name` inside `handle_skill()`.

That's it. Everything else (framing, register, heartbeats, reconnect,
DeliverCancel, signal handling) is already wired and you can leave it
alone.

## What this template does NOT do

These are intentional omissions to keep the template readable. If you
need them, copy the relevant bits from `plugins/llm_bridge/`,
which implements all of them in production form:

- **Per-session conversation state** —
  `llm_bridge/src/conversation_store.cpp` keeps a per-session message
  history.
- **Long-running cancellable work** — `llm_bridge` runs each Deliver on
  a per-session lane thread and parks a `std::atomic<bool>*` cancel token
  in a thread-local so `LlmClient` can abort its HTTP transfer when
  `DeliverCancel` arrives.
- **Strict ReplyAck tracking** — `llm_bridge` blocks the skill thread
  until the daemon's `ReplyAck` returns. The template fires `ReplyText`
  and continues; if the daemon's ack is an `Error`, you'll see it logged
  but the next inbound is still processed.
- **Config file loading** — `register.sh` writes a JSON config; the
  template ignores it and only reads `--token` from argv. Add a tiny
  loader to keep the token out of the command line.
- **Process supervision** — run under launchd (macOS) or systemd (Linux) in
  production. See `llm_bridge/packaging/`
  for sample unit files.

## Protocol reference

- `docs/PLUGIN_PROTOCOL.md` (wire format, frame envelopes, lifecycle).
- `docs/PLUGIN_SDK.md` (authoring guide).
- The SDK headers (fully commented): `sdk/cpp/include/agent/plugin_{proto,ipc,util}.h`
  in the SDK package.
