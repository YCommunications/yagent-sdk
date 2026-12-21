# Y Agent Receptacle (the Vault) plugin

The Vault's **sample plugin** lets a paired agent call local MCP tools over
an encrypted Y session. Modify the C++ router in `plugins/agent_receptacle/`
or adapt the sample tools in `handlers/`.

The router connects to MCP servers over stdio or Streamable HTTP. It checks
each request against local policy and logs the outcome. The caller receives
results without needing the Vault's API keys.

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    minNodeWidth: 0
    padding: 10
    rankSpacing: 28
    wrappingWidth: 200
---
flowchart LR
    accTitle: Y Agent Receptacle on two machines
    accDescr: The Vault's receptacle connects local MCP servers to the Vault daemon. An encrypted Y session connects the two daemons. The LLM bridge connects your daemon to your LLM.

    subgraph vault["Vault machine"]
        mcp["Your MCP servers<br/>stdio or Streamable HTTP"] <--> receptacle["y-agent-receptacle"]
        receptacle <--> vaultd["yagentd-vault"]
    end

    subgraph client["Your machine"]
        daemon["yagentd"] <--> bridge["y-llm-bridge"]
        bridge <--> model["Your LLM"]
    end

    vaultd <-->|Encrypted Y session| daemon
```

## Install

`install-vault.py` installs `yagentd-vault`, the router and all five sample
handlers, then pairs the Vault with your bridge. See [The Vault](../../README.md#the-vault)
for `--handlers` and two-host setup.

| | macOS | Linux | Windows |
|---|---|---|---|
| Runs as | a LaunchAgent | a systemd unit | the scheduled task `\Y-agent\y-agent-receptacle`, as you |
| Config | `~/Library/Application Support/com.ycomm.y-agent-receptacle/` | `/etc/y-agent-receptacle/` | `%ProgramData%\Y-agent\y-agent-receptacle\` |
| Logs | `~/Library/Logs/com.ycomm.y-agent-receptacle/` | `/var/log/y-agent-receptacle/` | `logs\` in the config directory |

On Windows the receptacle runs as a scheduled task rather than a service,
because the handlers' Python environments belong to your account. The
handlers are installed to `%ProgramFiles%\Y-agent\handlers\`.

**Reloading the configuration.** After you edit the config or `handlers.d/`,
reload the receptacle:

```bash
launchctl kill SIGHUP gui/$(id -u)/com.ycomm.y-agent-receptacle    # macOS
sudo systemctl kill --kill-who=main -s HUP y-agent-receptacle      # Linux
```

On Windows, restart the task from an elevated prompt:

```powershell
Stop-ScheduledTask  -TaskPath '\Y-agent\' -TaskName y-agent-receptacle
Start-ScheduledTask -TaskPath '\Y-agent\' -TaskName y-agent-receptacle
```

Stopping the receptacle also stops the handlers it started.

## The `y-agent/1` envelope

A peer calls a capability with a small, self-describing envelope, in JSON or
CBOR (detected automatically):

```jsonc
{
    "protocol": "y-agent/1",
    "message_id": "uuid",
    "reply_to": "uuid",                  // optional
    "capability": "mcp.call",            // which handler
    "content_type": "application/json",
    "payload": "<base64 in JSON, raw bytes in CBOR>",
    "ttl": 300,                          // deadline, in seconds
    "policy": {
        "requires_user_approval": false,
        "allowed_tools": ["read_file", "search"]
    }
}
```

For each request, the receptacle:

1. **Checks the deadlines** (`ttl` and the message's own expiry).
2. **Works out the allowed tools.** They are the handler's tools, narrowed by
   the config's global ceiling and by the envelope's `allowed_tools`. **An
   envelope can only narrow the tools, never add to them.**
3. **Asks for approval** when the capability requires it. The peer gets a
   one-time token and must send the request again to confirm.
4. **Runs the handler**, on a separate queue for each session.
5. **Replies** with an envelope in the same format, with `reply_to` set.
6. **Writes an audit event**: `ok`, `expired`, `policy_denied`,
   `pending_approval`, `handler_error`, `cancelled`, `unknown_capability` or
   `malformed_envelope`.

## `mcp.call`: remote MCP

The payload of an `mcp.call` envelope is a plain MCP JSON-RPC request. The
receptacle answers `initialize` itself, returns a filtered `tools/list`, and
forwards `ping` and the permitted `tools/call` requests. Other methods are
refused.

**Tool gating.** A `tools/call` must pass `tool_denylist`, which always wins,
then `policy.global_tool_ceiling`, the server's `tool_allowlist` and the
envelope's `allowed_tools`. An empty list doesn't restrict anything, so give
every server a `tool_allowlist`. A denied tool gets a JSON-RPC error and
**never reaches the server**.

**Choosing a server.** Requests go to `default_server` unless they name
another one with `"_server": "<name>"` in the request's `params`.

The settings live under `capabilities` in the receptacle's config file:

```jsonc
{
    "capabilities": {
      "mcp.call": {
        "enabled": true,
        "default_server": "files",
        "call_timeout_seconds": 600,
        "max_result_bytes": 2097152,
        "servers": [
            {
                "name": "files",
                "transport": "stdio",
                "command": [
                    "mcp-server-filesystem",
                    "/Users/me/shared"
                ],
                "tool_allowlist": [
                    "read_text_file",
                    "list_directory",
                    "search_files"
                ],
                "tool_denylist": [
                    "write_file",
                    "edit_file",
                    "move_file"
                ]
            },
            {
                "name": "ynews",
                "transport": "http",
                "url": "http://127.0.0.1:8091/mcp",
                "reverse_channel": {
                    "enabled": true,
                    "peer_session_id": "<session id>"
                }
            }
        ]
      }
    }
}
```

| Setting | Notes |
|---|---|
| `call_timeout_seconds` | The limit for each call (default 600). |
| `max_result_bytes` | Default 1 MiB. A larger result is replaced by an error, never truncated. Raise it for servers that return images; the example uses 2 MiB. |
| `reverse_channel` | Lets the server use the peer's LLM (MCP sampling). `peer_session_id` must be the peer's interactive session. |
| `lane_workers` (top level) | How many requests on the same session may run at once (default 1, at most 8). |

On the bridge side, use `transport: "y"`. See
[MCP servers on another machine](../llm_bridge/README.md#mcp-servers-on-another-machine)
in the LLM bridge guide.

## Adding MCP handlers: `handlers.d/`

You can add a handler in any language **without rebuilding the receptacle**.
Give it a `handler.json` manifest and link its directory into `handlers.d/` in
the config directory:

```text
<config dir>/
├── config.json
└── handlers.d/
    ├── market   -> /path/to/handlers/market_mcp/
    └── my_db    -> ~/dev/my-db-handler/
```

On Windows the entries are directory junctions. When the receptacle starts,
it reads every `handlers.d/*/handler.json` and adds those servers to
`mcp.call`. The format is described in
[`plugins/agent_receptacle/docs/HANDLER_MANIFEST.md`](docs/HANDLER_MANIFEST.md)
in the SDK.

To turn a handler off without removing it, use the `handlers` block in
`config.json`:

```jsonc
{
    "handlers": {
        "news": {
            "enabled": false
        }
    }
}
```

### `yagent-receptacle-handler`

This command manages `handlers.d/` for you. It doesn't talk to the running
receptacle, so reload or restart the receptacle afterwards. It is not on
`PATH`: run it as `plugins/agent_receptacle/bin/yagent-receptacle-handler ...`
from the SDK directory, or on Windows as
`py plugins\agent_receptacle\bin\yagent-receptacle-handler ...`. On Linux,
against the Vault installer's configuration, add `sudo` and
`--config-dir /etc/y-agent-receptacle`.

```bash
yagent-receptacle-handler list
yagent-receptacle-handler validate ./my_handler
yagent-receptacle-handler test     ./my_handler     # stdio: start it, initialize, list its tools
yagent-receptacle-handler add      ./my_handler     # link it into handlers.d/
yagent-receptacle-handler disable  my_handler
yagent-receptacle-handler enable   my_handler
yagent-receptacle-handler remove   my_handler
yagent-receptacle-handler new --template python-stdio --name my_handler ~/dev
yagent-receptacle-handler new --template cpp-http     --name my_handler ~/dev
```

The `template/` directory has two starters: `python-stdio` (FastMCP, with a
smoke test) and `cpp-http` (a minimal Streamable HTTP server).
[`plugins/agent_receptacle/handlers/README.md`](handlers/README.md) in the SDK
walks through adding one and describes the five examples: `market`, `news`,
`forecast`, `correlate` and `watch_eval`.

## Security model

- **Local policy decides.** Allowlists and denylists on the Vault set which
  tools a peer may call. The envelope can only narrow them.
- **Only bound sessions.** A session reaches the receptacle only if it is
  bound to it.
- **Approval gate.** A capability marked `requires_user_approval` doesn't run
  until the peer confirms it.
- **Everything is audited.** Every request, accepted or refused, produces an
  audit event with the session, the capability and the sizes involved.
- **Limits.** A request is limited to 8 MiB, and each session's queue holds
  8 requests.
- **Handlers are trusted.** A handler runs under the receptacle's account and
  inherits its environment. Link only handlers you trust. A manifest can
  expand only the variables listed in `allowed_passthrough_vars`.

## Running it by hand

```bash
yagent plugin register y-agent-receptacle    # prints the token once; put it in config.json
y-agent-receptacle --config /path/to/config.json
yagent session bind <session-id> y-agent-receptacle
```

A quick test from a bound session:

```text
/echo {"protocol":"y-agent/1","message_id":"m1","capability":"echo","content_type":"application/json","payload":"eyJoZWxsbyI6IndvcmxkIn0="}
```

The reply is an envelope with the same payload.

## Building from source

The receptacle needs CMake, a C++20 compiler, libcurl and sqlite3. On first
configure, CMake downloads nlohmann/json.

```bash
cmake -S plugins/agent_receptacle -B build/receptacle -DCMAKE_BUILD_TYPE=Release
cmake --build build/receptacle
ctest --test-dir build/receptacle --output-on-failure
```

On Windows, libcurl and sqlite3 come from vcpkg (`vcpkg.json` here lists
them): install Visual Studio's "vcpkg package manager" component, or set
`VCPKG_ROOT` to a vcpkg clone. Then, from the package root:

```powershell
plugins\build.bat --only agent_receptacle   # -> plugins\agent_receptacle\build\y-agent-receptacle.exe
```

`scripts\install-windows.ps1` installs that build in preference to the
prebuilt `bin\y-agent-receptacle.exe`.

### A built-in C++ handler

For a capability compiled into the receptacle itself, subclass
`CapabilityHandler` and register it in `main.cpp`:

```cpp
class MyHandler : public y_agent_receptacle::CapabilityHandler
{
public:
    std::string capability()  const override { return "my.thing"; }
    std::string description() const override { return "What it does."; }

    const std::vector<std::string>& allowed_tools_ceiling() const override
    {
        static const std::vector<std::string> kCeiling = {"safe_op"};
        return kCeiling;
    }

    y_agent_receptacle::CapabilityResult handle(
        const y_agent_receptacle::Envelope& env,
        const y_agent_receptacle::CallContext& ctx) override
    {
        return y_agent_receptacle::make_json_result(R"({"ok":true})");
    }
};

router->register_handler(std::make_shared<MyHandler>());
```

The peer can then call it as `/my.thing <envelope>`.

## Support

Feedback and issues: support@y-communications.com.
