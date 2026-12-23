# Y-Agent Plugin SDK API

After [installing the SDK](../README.md#get-started), connect your plugin
to `yagentd` over a local socket. Use the C++ SDK or implement the
[plugin protocol](PLUGIN_PROTOCOL.md) in any language.

## Where to start

The SDK ships **sample source code for you to modify**. Start with the
template or echo, then borrow patterns from the larger examples.

| Path | Use it for |
|---|---|
| `sdk/cpp/` | The three C++ modules below. `PLUGIN_SDK_DIR` is this directory. |
| `plugins/template/` | C++ starter. Rename `y-template` and replace `handle_skill()`. |
| `plugins/echo/` | [Python starter](#python-echo-example) with its own CBOR codec and no dependencies. |
| `plugins/llm_bridge/` | [LLM bridge](../plugins/llm_bridge/README.md): connect a model and expose MCP tools as skills. |
| `plugins/y-news/` | [y-news](../plugins/y-news/README.md): a Python MCP service behind the bridge's `/ynews` skill, not a direct `yagentd` plugin. |
| `plugins/agent_receptacle/` | [Data Vault](../plugins/agent_receptacle/README.md): route requests to your own MCP handlers under a local policy. |
| `plugins/remote/` | [Y Remote](../plugins/remote/README.md): wrap a terminal program using `stream/1`. |

## Authentication and registration

For a regular plugin, register an ID under **Plugins** in the Console or run:

```bash
yagent plugin register my-plugin
```

Save the token when shown. Keep it in owner-only configuration (`0600` on
macOS/Linux). Registering the same ID again replaces its token.

Start the plugin and bind it under **Sessions**. From the CLI, use
`yagent session bind SESSION_ID my-plugin` for an existing session or
`yagent session new --name NAME --bind my-plugin` to bind at pairing.
Only bound plugins receive the session's messages.

Use the daemon's [plugin socket](PLUGIN_PROTOCOL.md#1-transport), not the
CLI socket. Set `YAGENTD_PLUGIN_SOCKET` or pass `--socket` to template or echo.

## Talking to the daemon

1. Send `Register` with `plugin_id`, `plugin_token` and your skills. Wait
   for `RegisterAck`. Send `Heartbeat` every 15 seconds when idle.
2. Answer each `Deliver` with one `ReplyText`. For no peer reply, set
   `acknowledged=true` and leave `text` empty. Wait for `ReplyAck`.
   On `DeliverCancel`, stop work without replying.
3. To send independently, use `SendText` on a bound session. Check
   `SendTextAck.delivered` for relay acceptance, or set `retry` to let
   `yagentd` keep trying while the network is down. For peer confirmation,
   negotiate `delivery/1` and handle `DeliveryNotice`.

Process one message at a time per session if order matters. On reconnect,
register again and deduplicate replayed deliveries by `(session_id, message_id)`.
Use `Unregister` for a clean shutdown. See the [lifecycle](PLUGIN_PROTOCOL.md#8-lifecycle).

## Skills

Publish [skill descriptors](PLUGIN_PROTOCOL.md#6-skill-descriptor) at registration.
`SkillUpdate` replaces the whole list. A skill name already owned by another
plugin causes `SkillNameConflict`. On bound sessions your `help`,
`skills` or `whoami` skills take precedence over the daemon's built-ins
(see [routing](PLUGIN_PROTOCOL.md#123-routing)).

## Public C++ API

The three stable modules in `sdk/cpp/` require C++20 and no third-party
libraries on macOS, Linux or Windows. The daemon uses the same code.

### Protocol and codec

Header: `<agent/plugin_proto.h>`; source: `plugin_proto.cpp`.

| Symbol | Role |
|--------|------|
| `agent::plugin::Frame` and payload structs | Stable protocol model. Field names and Kind tag values are pinned for v1. |
| `agent::plugin::encode`, `encode_framed`, `decode` | CBOR frame codec. |
| `agent::plugin::kSdkVersion`, `kProtocolVersion`, `kMaxFrameBytes`, `kMaxFrameItems`, `kMaxMessageBytes` | SDK release, wire version and frame/message limits. |
| `agent::plugin::kFeatureStream1`, `kFeatureMedia1`, `kFeatureDelivery1`, `kMaxMediaBytes`, `kMaxMediaFrameBytes` | `stream/1`, `media/1` and `delivery/1` — PLUGIN_PROTOCOL.md §12 and §13. |
| `agent::plugin::ErrorCode` | The numeric codes an `ErrorResponse` can carry. |

### Transport

Header: `<agent/plugin_ipc.h>`; source: `plugin_ipc.cpp`.

Symbols below are in `agent::plugin::ipc`.

| Symbol | Role |
|--------|------|
| `read_frame` | Stateless frame reader for blocking sockets. Optional `max_len` sets the frame ceiling. |
| `FrameReader` | Stateful reader for sockets with a receive timeout; retains partial frames across timeouts. |
| `write_frame` | Writes a frame; uses `MSG_NOSIGNAL` on Linux. |
| `write_frame_with_timeout` | Writes with a time limit so a stalled daemon cannot block the writer indefinitely. |
| `disable_sigpipe` | Call after connecting. Sets `SO_NOSIGPIPE` on macOS; no-op on Linux and Windows. |
| `ignore_sigpipe`, `block_sigpipe_on_this_thread` | Process-wide / per-thread SIGPIPE suppression for code that writes with `write(2)`. No-ops on Windows. |
| `default_socket_path` | Resolves `$YAGENTD_PLUGIN_SOCKET`, then the platform default. |
| `default_socket_path_for` | The platform default for a named socket (`"yagentd"`, `"yagentd-plugins"`), without the environment override. |

The portable `AF_UNIX` helpers use `int` socket handles and `errno` on all
three platforms.

| Symbol | Role |
|--------|------|
| `connect_unix` | Connects to a socket path. `ENOENT`: nothing there (daemon not running); `ECONNREFUSED`: nobody listening; `EACCES`: another account's socket. Optional `error` text names the failed step. |
| `listen_unix`, `accept_socket` | Bind + listen (replacing a stale socket file, owner-only) and accept. |
| `shutdown_socket` | Shuts both directions down **and wakes any thread blocked on the socket**. Plain `shutdown(2)` does not wake a blocked call on Windows; this does, on every platform. |
| `close_socket` | `close(2)` / `closesocket`. |
| `read_some`, `send_some`, `write_some` | Byte I/O with `read`/`send`/`write` semantics and `errno`. |
| `set_recv_timeout`, `set_send_timeout` | Socket timeouts. A timed-out read fails with `EAGAIN` and loses no bytes. |
| `set_nonblocking`, `set_send_buffer` | `O_NONBLOCK` / `FIONBIO`; `SO_SNDBUF`. |
| `poll_sockets`, `PollFd`, `kPoll*` | `poll(2)` over sockets with platform-neutral event bits. |
| `socket_pair` | A connected pair, like `socketpair(2)`. |
| `remove_socket_file`, `socket_file_exists` | Use these rather than `std::filesystem` (a Windows socket file is a reparse point `std::filesystem::exists` rejects). |
| `socket_startup` | Winsock start-up; a no-op elsewhere. The helpers call it themselves. |

Use **`FrameReader` for timed reads**. `read_frame` loses partial frames on
timeout. After negotiating `media/1`, set `FrameReader::set_max_frame_bytes`
or `read_frame`'s `max_len` to `kMaxMediaFrameBytes`.

### Utilities

Header: `<agent/plugin_util.h>`; source: `plugin_util.cpp`.

Symbols below are in `agent::plugin::util`.

| Symbol | Role |
|--------|------|
| `base64_encode`, `base64_decode` | RFC 4648 standard alphabet, used by envelope payloads and client app `*_b64` fields. |
| `feed_sse` | Incremental SSE reassembly across arbitrary chunk boundaries. |
| `extract_jsonrpc_body` | Extracts JSON-RPC from a buffered `application/json` or `text/event-stream` response. |

Operating-system helpers use UTF-8 paths.

| Symbol | Role |
|--------|------|
| `random_bytes` | The system's cryptographic random source. Fails rather than fall back. |
| `utc_time`, `local_time` | Thread-safe `gmtime_r` / `localtime_r` (`gmtime_s` / `localtime_s` on Windows). |
| `atomic_write_file`, `AtomicWriteOptions` | Temp file + rename, optionally flushed to disk. On Windows the replace is retried while another process has the target open. |
| `restrict_to_owner`, `make_private_dir` | Mode 0600 / 0700. No-ops on Windows, where the directory's ACL decides. |
| `executable_path`, `parent_dir`, `is_executable_file` | This program's path, and path helpers. |
| `kPathListSeparator`, `kExecutableSuffix` | `:` and `""`, or `;` and `".exe"`. |
| `temp_dir`, `user_data_dir`, `AppDirNames` | The temp directory and the per-user data directory by each platform's convention (Windows: `%LOCALAPPDATA%\Y-agent\<name>`). |
| `set_env`, `unset_env` | `setenv` / `unsetenv`. |
| `prepare_terminal`, `terminal_size`, `Terminal` | Console set-up (Windows: UTF-8 output and ANSI sequences) and size. |
| `install_stop_handlers`, `stop_requested`, `request_stop`, `wait_for_stop` | One stop request for SIGINT/SIGTERM, Ctrl+C / console close on Windows, and a Windows service stop. |
| `install_reload_handler`, `take_reload_request` | SIGHUP, or the Windows service control "parameters changed". |
| `run_service` | Runs the program as a Windows service (returns `body()` directly elsewhere). |
| `redirect_output_to_logs` | Appends stderr/stdout to `<dir>/<name>.err.log` / `.out.log`; what a Windows service needs. |
| `stamp_log_lines` | Starts every `std::cerr` line with date, host and `program[pid]`, as syslog files do, and writes it whole. |
| `utf8_to_wide`, `wide_to_utf8` | Windows only. |
| `command_line` | Windows only: the `CreateProcess` command line for an argv, quoted as the C runtime splits it back. |

On Windows link `ws2_32`, `bcrypt` and `advapi32` (the template's
`CMakeLists.txt` does), and keep its UTF-8 code-page manifest.

## Examples

These sample helpers are not part of the stable C++ API.

| Example | Useful patterns |
|---|---|
| `y_llm_bridge::PluginClient` | Socket ownership and `send_text(...)` acknowledgement handling. |
| `y_llm_bridge::Skill`, `ReplyChannel`, `g_dispatch_cancel_token` | Cancellation, reply acceptance and per-session work queues. |
| `y_llm_bridge::AgentTool::invoke_for_session` | Session-aware tool calls and hidden routing metadata. |
| `y_agent_receptacle::PluginClient::send_text` | Background messages and alert delivery. |
| `plugins/template/src/main.cpp` | Minimal plugin with free functions; customize `handle_skill()`. |

## Building plugins

Use CMake 3.19+ and a C++20 compiler: Xcode Command Line Tools on macOS,
GCC or Clang on Linux, or Visual Studio 2022 Build Tools with **Desktop
development with C++** on Windows. From the SDK root:

```bash
plugins/build.sh --only template
```

```powershell
plugins\build.bat --only template
```

Replace `template` with `llm_bridge`, `agent_receptacle` or `remote`, or
omit `--only template` to build all C++ plugins. Output goes to
`plugins/<name>/build/`. The bridge and Vault need libcurl; the Vault also
needs SQLite. Windows builds use vcpkg for these libraries.

Outside the SDK tree, pass `-DPLUGIN_SDK_DIR=/abs/path/to/sdk/cpp` to CMake.

## Python echo example

With `yagentd` running, register and start `plugins/echo/echo.py` from the
SDK root. On macOS or Linux:

```bash
cd plugins/echo
if [ "$(uname -s)" = Linux ]; then
    export YAGENTD_PLUGIN_SOCKET=/run/yagentd/yagentd-plugins.sock
fi
./register.sh --run
```

On Windows with the installed service, open a new PowerShell:

```powershell
cd plugins\echo
powershell -ExecutionPolicy Bypass -File register.ps1 -Run -Socket "$env:ProgramData\Y-agent\run\yagentd\plugins\yagentd-plugins.sock"
```

In the paired chat, send `/bind echo`, then `/echo hello`. Expect `hello`.
Send `/unbind` to clear your selection. To remove the sample, stop it and
run `yagent plugin unregister y-echo`.

## Stream agents and Y Remote

`yagent run` provisions a stream agent and launches `y-run`. To test your
own wrapper build, pass `--y-run PATH`. See [protocol §12](PLUGIN_PROTOCOL.md)
for ordering, leases and routing.

## Agent-to-agent calls

The [Vault sample](../plugins/agent_receptacle/README.md) exchanges `y-agent/1`
envelopes over a paired session ([protocol §11](PLUGIN_PROTOCOL.md)).
An MCP server can request `sampling/createMessage` during `mcp.call`.
Handle the reverse `mcp.server_request` before the per-session queue so
the original call can finish.

## Support

Feedback and issues: support@y-communications.com.
