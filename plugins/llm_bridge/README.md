# LLM bridge plugin

The LLM bridge is a **sample plugin** for `yagentd`. Modify the C++ source
in `plugins/llm_bridge/` to add skills or connect your own tools. It calls
an OpenAI-compatible `/v1/chat/completions` endpoint, local or hosted.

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
    accTitle: LLM bridge connections
    accDescr: Y Communicator reaches yagentd over a Y session. The bridge connects to yagentd over the plugin socket, to your LLM over HTTP, and to MCP servers such as y-news.

    phone["Y Communicator"] <-->|Y session| daemon["yagentd"]
    daemon <-->|Plugin socket| bridge["y-llm-bridge"]
    bridge <-->|HTTP| model["Your LLM"]
    bridge <-->|MCP| mcp["MCP servers<br/>y-news, your own"]
```

From the phone you get these commands:

| Command | What it does |
|---|---|
| plain text, or `/chat <text>` | Chat with your model. The conversation history is kept per session. |
| `/agent <question>` | A tool-using assistant. It can check the time, search the web and read pages, and reach Vault tools when a Vault is connected. `install.py` leaves it off and `install-vault.py` turns it on (or set `skills.agent.enabled` to `true`). |
| `/summarize <text or https URL>` | Summarizes the text or the page. |
| `/translate <language> <text>` | Translates, for example `/translate es Good morning`. |
| `/code-review <code>` | Reviews a snippet. |
| `/clear` | Starts a fresh conversation. |
| `/<server>` | One command per connected MCP server, for example `/ynews`. |

## Install

From the SDK root, substitute your endpoint and model:

```bash
./install.py --with bridge --llm-url http://127.0.0.1:8080 --llm-model my-model
```

The installer registers and configures the bridge as a service. New phone
sessions bind it by default in the Console. For an existing session, add
the binding under **Sessions** or run `add-session.py --session ID`.
Test with `/chat hello` from your phone.

To install it by hand:

```bash
# macOS / Linux
yagent plugin register y-llm-bridge             # prints the token once
plugins/llm_bridge/scripts/install.sh --token <token> --enable-service
yagent session bind <session-id> y-llm-bridge
```

On Linux, next to the daemon the SDK installer set up (a system service),
install the bridge as a system service too and give it that daemon's sockets:

```bash
sudo plugins/llm_bridge/scripts/install.sh --system --token <token> \
    --agent-socket /run/yagentd/yagentd.sock \
    --plugin-socket /run/yagentd/yagentd-plugins.sock --enable-service
```

```powershell
# Windows, elevated (yagentd must already be installed)
powershell -ExecutionPolicy Bypass -File plugins\llm_bridge\scripts\install-windows.ps1 -LlmUrl http://127.0.0.1:8080
yagent session bind <session-id> y-llm-bridge
```

The Windows installer gets the token from the daemon itself and runs the
bridge as the `y-llm-bridge` service.

Check that it is working:

```bash
yagent plugin list       # the online column shows yes for y-llm-bridge
yagent skills            # chat, summarize, translate, code-review, clear, ...
```

To uninstall, run `scripts/uninstall.sh [--purge-config]`, or
`scripts\uninstall-windows.ps1 [-PurgeConfig]` on Windows.

## Configuration

The bridge reads one JSON file. `dist/y-llm-bridge.example.json` is a
complete, commented example. Restart the bridge after you edit it.

| | macOS | Linux | Windows |
|---|---|---|---|
| Config (installed) | `~/Library/Application Support/com.ycomm.y-llm-bridge/config.json` | `/etc/y-llm-bridge/config.json` (per-user install: `~/.config/y-llm-bridge/`) | `%ProgramData%\Y-agent\y-llm-bridge\config.json` |
| Logs | `~/Library/Logs/com.ycomm.y-llm-bridge/` | `/var/log/y-llm-bridge/` (system) or `${XDG_STATE_HOME:-~/.local/state}/y-llm-bridge/` (per-user) | `%ProgramData%\Y-agent\y-llm-bridge\logs\` |

The account that ran the installer can read and edit the config, including
any credentials in it. The Y-Agent Console uses that access to save which
sessions receive alerts. On Windows, the service and Administrators can read
it too.

### Connection

| Key | Default | Notes |
|---|---|---|
| `token` | (required) | The token printed by `yagent plugin register`. |
| `daemon_socket` | `"auto"` | The daemon's plugin socket. |
| `llm_server.base_url` | `http://127.0.0.1:8080` | Your OpenAI-compatible endpoint. |
| `llm_server.api_key` | `""` | Sent as `Authorization: Bearer <key>`, to this endpoint only. |
| `llm_server.default_model` | `gpt-oss-120b` | Sent as `model` on every request. |
| `llm_server.reasoning_effort` | `""` | A hint for thinking models: `low`, `medium` or `high`. Empty leaves it to the model's server. The example config uses `medium`. |
| `llm_server.request_timeout_seconds` | `600` | Per request. |
| `llm_server.max_in_flight` | `2` | Concurrent requests to the model. |

### Skills

Each built-in skill has `enabled`, `system_prompt`, `max_tokens` and
`temperature`. A `prompts.json` applied after the config overrides
`system_prompt` (and the agent's `empty_retry_nudge`). The installer writes
that file next to the config, seeded from `dist/prompts.example.json`. If the
file is missing, the config values stand.

| Skill | Other keys |
|---|---|
| `chat` | `history_turns` (default 8): the number of exchanges remembered per session. |
| `agent` | `history_turns` (4), `max_iterations` (4): tool rounds before the final answer; `max_tool_result_chars`. |
| `summarize` | `inline_text_max_bytes`, `url_timeout_seconds`, `url_max_body_bytes`, `url_max_redirects`. |
| `translate`, `code-review` | none |

`/summarize` and `web_fetch` resolve each URL and redirect locally and connect
to a checked public IP address. Hostnames must resolve on the bridge host.
HTTP proxies must support `CONNECT` to the checked address and the URL's
port. The original hostname is still used for HTTP and TLS verification.

### Web search

`/agent` can search the web through a [SearXNG](https://docs.searxng.org)
instance:

```json
{
    "web_search": {
        "enabled": true,
        "provider": "searxng",
        "base_url": "http://localhost:8888"
    }
}
```

Without it, the agent still has `current_time` and `web_fetch`.

### MCP servers

Each healthy MCP server in `mcp.servers` becomes a command. Its name is the
one the server reports when it connects. y-news reports `ynews`, so its
command is `/ynews`. The command uses the server's tools through your model:

```json
{
    "mcp": {
        "servers": [
            {
                "enabled": true,
                "url": "http://127.0.0.1:8091/mcp",
                "alert_pump": true,
                "alert_wait_tool": "news_wait_alert",
                "alert_session_ids": [
                    "<session id>"
                ],
                "sampling": {
                    "enabled": true,
                    "max_per_minute": 100
                }
            }
        ]
    }
}
```

| Key | Notes |
|---|---|
| `url` | The server's Streamable HTTP endpoint. |
| `timeout_seconds`, `tool_timeout_seconds` | Limits for control calls (30 s) and for tool calls (600 s). |
| `alert_pump`, `alert_wait_tool` | Forward the server's alerts to the phone. |
| `alert_ack_tool`, `alert_consumer_id` | Acknowledge each alert once it is delivered, so an undelivered alert is retried. y-news uses `news_ack_alert`. |
| `alert_session_ids` | The sessions allowed to receive alerts. |
| `name_hint` | A label for this entry in the bridge log. It does not change the command name. |
| `sampling` | Lets the server use your model, for example so y-news can write summaries. |

The bridge checks each server regularly. A server that stops answering loses
its command until it comes back. When a server's tools change, the command
is updated without a restart.

To give a server's command its own prompt or limits, add a `skills.<name>`
block with the same keys as `skills.agent`.

**Alerts from the phone.** Send these to an alert-enabled command, such as
`/ynews`:

```text
/ynews alerts on                 receive alerts in this conversation
/ynews alerts off                stop them
/ynews alert_sessions            list the conversations that receive alerts
```

These work for conversations listed in the server's `alert_session_ids`.
`add-session.py --alerts ynews` adds one and restarts the bridge.

Anything else, such as "alert me about elections in France", goes to the
model, which manages the server's watches for you.

### MCP servers on another machine

An MCP server can also run on a different computer, behind a Vault (see the
[Vault guide](../agent_receptacle/README.md)). The bridge then reaches it
over a paired Y session instead of HTTP. The command, the tools and their
schemas stay the same:

```json
{
    "enabled": true,
    "transport": "y",
    "y_session_id": "<session to the Vault>",
    "y_alert_session_id": "<a second session, used only for alerts>",
    "y_server": "ynews",
    "alert_pump": true,
    "alert_wait_tool": "news_wait_alert"
}
```

Each alert-enabled remote server needs its own alert session, so that waiting
for alerts never delays your questions.

### The Vault (`/agent` with tools)

`install-vault.py` connects the bridge to a Vault and fills in this block:

| Key | Notes |
|---|---|
| `analyst.enabled` | Turns the Vault connection on. |
| `analyst.vault_session_id` | The session paired with the Vault. |
| `analyst.vault_tools_path` | The Vault's tool catalogue, so the model knows which tools exist. |

`/agent` can then call the Vault's tools, such as market data, news and
forecasts, and set up watches that alert you.

The model never registers a watch on its own. It proposes the watch and the
phone shows an approve button. Tapping it sends `/approve <token>`, and the
bridge registers the watch once with the proposed arguments. If the proposal
was already used or cancelled, ask for a new one.

## Running it by hand

```bash
y-llm-bridge --config /path/to/config.json
```

Omit `--config` to use the platform default: the Application Support path on
macOS, `~/.config/y-llm-bridge/config.json` (or `$XDG_CONFIG_HOME`) on Linux,
and `%LOCALAPPDATA%\Y-agent\y-llm-bridge\config.json` on Windows. The Windows
service is started with the ProgramData path in the table above.

The log shows `registered with daemon` once the bridge is connected. If
`yagent plugin list` shows `no` in the online column, the bridge can't reach your model or
the daemon. The log explains which.

## Building from source

The bridge needs CMake, a C++20 compiler and libcurl's development files
(`brew install curl`, or `apt install libcurl4-openssl-dev`):

```bash
cmake -S plugins/llm_bridge -B build/llm_bridge -DCMAKE_BUILD_TYPE=Release
cmake --build build/llm_bridge
ctest --test-dir build/llm_bridge --output-on-failure
```

On Windows, libcurl comes from vcpkg (`vcpkg.json` here lists it): install
Visual Studio's "vcpkg package manager" component, or set `VCPKG_ROOT` to a
vcpkg clone. Then, from the package root:

```powershell
plugins\build.bat --only llm_bridge     # -> plugins\llm_bridge\build\y-llm-bridge.exe
```

`scripts\install-windows.ps1` installs that build in preference to the
prebuilt `bin\y-llm-bridge.exe`.

See the [plugin authoring guide](../../docs/PLUGIN_SDK.md#examples) for
queue, cancellation and tool call examples.

## Support

Feedback and issues: support@y-communications.com.
