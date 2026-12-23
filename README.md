# Y-Agent SDK

The Y-Agent SDK allows you to connects AI agents, LLMs, MCP Servers, CLI
tools and control them remotely. The local service (`yagentd`) pairs with
[Y Communicator app](https://y-communications.com/download.html) or another
agent over an end-to-end encrypted Y Network session. No public port or server
of your own is needed. You can also pair devices and run terminal programs
from the **Y-Agent Console** in your browser or the `yagent` tool. All traffic is
post-quantum end-to-end encrypted and no user account is required.

**Plugin Source Code.** The SDK includes source code under `plugins/` for you
to run, study and modify: the LLM bridge (`llm_bridge`) connects a model,
y-news exposes local tools through the Model Context Protocol (MCP), and
the Data Vault (`agent_receptacle`) shares tools with another agent.
All three are optional.

## Releases

**To use the SDK, download a [release archive](https://github.com/YCommunications/yagent-sdk/releases/tag/v1.0.11)
which includes installers, service and plugin binaries, and the SDK Console. This repository
holds the same source code for editing and building yagent plugins.**

The latest release of the Y-Agent SDK can be found on the Releases page on GitHub.

- Current Version: v1.0.11
- Date: 2026-12-23
- Release: [v1.0.11](https://github.com/YCommunications/yagent-sdk/releases/tag/v1.0.11)

#### Changelog

- **v1.0.11** (2026-12-23)
  - Proxy support added (`install.py --proxy <PROXY_URL>,<PROXY_URL2>`).
  - Added Google Antigravity (`agy`) coding agent profile.
  - Send a notification or ask for a reply from any MCP agent without wrapping the app.
  - Minor bug fixes and improvements.

- **v1.0.10** (2026-12-21)
  - Initial public release.


## Requirements

| | macOS | Linux | Windows |
|---|---|---|---|
| System | macOS 14 (Sonoma) or later | A distribution with systemd | Windows 10 (22H2) or Windows 11 |
| Processor | Apple silicon or Intel (one archive) | x86_64 or arm64 | x86_64 or arm64 |
| Installs as | Your regular account | An account with `sudo` access | An administrator (PowerShell, **Run as administrator**) |
| Libraries | Included with macOS | libcurl, plus SQLite for the Vault | Included with Windows |

- **Installer and Console:** Python 3.9+ (`xcode-select --install` on macOS
  or python.org). The Console supports Safari 15+, Chrome, Edge and Firefox.
- **y-news and Vault sample handlers:** Python 3.11+ with `venv`
  (`python3-venv` on Debian/Ubuntu; Python 3.13 on Windows on Arm).
  Use `--python PATH` to select an interpreter.
- **Network:** Internet access and an SDK credential.
- **Phone:** Y Communicator. Free includes Y Remote, 5 open sessions and
  files up to 1 MB. Pro allows unlimited open sessions and files up to 10 MB.
- A compiler is needed only to [build C++ plugins](docs/PLUGIN_SDK.md#building-plugins).

## Get started

### 1. Get a credential, download the SDK and app

- Request a [free 90-day SDK credential](https://y-communications.com/access.html)
  and verify your email. Keep the credential we email you private.
- Download the SDK release archive for your platform from the
  [Releases page](https://github.com/YCommunications/yagent-sdk/releases/tag/v1.0.11).
- For phone access, install [Y Communicator](https://y-communications.com/download.html).

### 2. Install and pair

[Download the SDK](https://github.com/YCommunications/yagent-sdk/releases/tag/v1.0.11)
for your system and check the archive against its `.sha256` file
before extracting it: `shasum -a 256 -c ARCHIVE.sha256` on macOS,
`sha256sum -c ARCHIVE.sha256` on Linux, `Get-FileHash ARCHIVE` on Windows.
Then run the installer from the extracted directory:

```bash
./install.py            # macOS and Linux
```

```powershell
python install.py       # Windows, in PowerShell run as administrator
```

1. For a shell-only setup, leave the LLM bridge and y-news at **No**.
   When prompted, paste the entire credential line.
2. Accept the offer to open the Console. In Y Communicator, choose
   **Add Session** and scan the invite QR code. The first phone session
   created in the Console defaults to one year and binds the bridge if installed.
3. Select **Send a test message**. The Console confirms relay acceptance;
   check your phone for the message from `/console`.

### 3. Connect a shell

Choose **Connect a shell** after pairing. In **Remote Agents**, review the
shell and session, then open it in a terminal. Or run this in a new terminal:

```bash
yagent run --name zsh --sessions ID -- zsh    # on Linux, your shell (usually bash)
```

```powershell
yagent run --name powershell --sessions ID -- powershell    # Windows, in an ordinary PowerShell
```

Replace `ID` with your phone's session ID from `yagent session list`. A
unique prefix works; separate several sessions with commas. `--name` is the
name you use on the phone.

**The default `prompt` mode lets the phone run commands as you.** Use
`--mode mirror` for viewing only or `--mode approve` to also allow answers
to cards and interrupts.

### 4. Use it from your phone

Send `/shell ls` (`/shell dir` on Windows) in the paired chat.
Use `/shell /screen` to toggle the live screen and `/shell /stop` to
interrupt the program (^C). If the bridge or another agent shares the session,
send `/bind shell` to route plain text to the shell. `/help` lists commands.

`shell` is the name the Console gives the shell. If you started it with
another `--name`, use that instead, for example `/zsh ls`.

**Upgrading.** Run the new installer with the modules you use. It keeps
all current sessions, configurations, and archive. If you add the
LLM bridge, bind it to an existing session under **Sessions** or run
`add-session.py --session ID`.

**Renewal.** Check **General** or `yagent service status` for the expiry
date. [Renew](https://y-communications.com/access.html) with the same email
starting 10 days before expiry. Install the new credential like an upgrade.
If you use the Vault, renew its credential too: run `install-vault.py` and
paste the new one when asked, or pass it with `--credentials`. Pressing Enter
keeps the old one.

### Pairing another phone or host

Create an invite under **Sessions → New Session** or run
`yagent session new --name NAME`. Scan Invite QR code on a phone, or transfer the
private link to another host and use **Join a link** or
`yagent session join --link-file PATH` there. To bind the bridge at pairing,
leave it selected in the Console or add `--bind y-llm-bridge` to `session new`.

### Full SDK installation

To try all three samples, supply your own OpenAI-compatible model endpoint
when prompted:

```bash
./install.py --with bridge --with news        # macOS and Linux
./install-vault.py
```

```powershell
python install.py --with bridge --with news   # Windows, as administrator
python install-vault.py
```

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    nodeSpacing: 24
    rankSpacing: 28
    padding: 10
    wrappingWidth: 220
---
flowchart TB
    phone["Y Communicator"] <--> relay["Y Network relays"]

    subgraph sdk["install.py with bridge and news"]
        daemon["yagentd<br/>Agent service"]
        daemon --- tools["Y-Agent Console<br/>yagent CLI and Y Remote"]
        daemon <--> bridge["llm_bridge<br/>Example plugin"]
        bridge <-->|Local MCP| news["y-news<br/>Example MCP service"]
    end

    subgraph vault["install-vault.py for Data Vault"]
        vaultd["yagentd-vault<br/>Separate daemon"]
        vaultd <--> router["y-agent-receptacle<br/>Capability router"]
        router <-->|MCP| handlers["Example tool handlers<br/>market · news · forecast<br/>correlate · watch_eval"]
    end

    relay <-->|App and Vault sessions| daemon
    relay <-->|Vault session| vaultd
    bridge <--> model["Your OpenAI-compatible<br/>model endpoint"]
```

### Networks that need a proxy

If a firewall blocks direct outgoing connections, install with your proxy:

```bash
./install.py --proxy http://proxy.example.com:3128
```

`http://user:password@host:port` and `socks5h://host:port` work too; write
special characters in the password as `%XX`. A re-run keeps the setting and
`--proxy none` removes it. `install-vault.py` takes the same option.

For a primary and backup proxies, separate them with commas, without spaces:

```bash
./install.py --proxy http://proxy1.example.com:3128,http://proxy2.example.com:3128
```

The agent service checks them every 20 seconds, uses the next one that works
when the primary fails, and returns to the primary once it is stable again.

The proxy must allow `CONNECT` to Y nodes and the push relay on the ports
described under [Requirements](#requirements). It must not decrypt TLS for
node connections: the agent accepts only the nodes' own certificates. The
daemon log names the proxy in use. The setting covers the
agent service, not the LLM bridge or y-news. Phones use the proxy set for
their own Wi-Fi network or VPN.

## Y-Agent Console

Run the local Console with the command (`python ./console/y-console.py`).
Its one-time sign-in link expires in 2 minutes. Check service logs,
manage bindings and alerts, or switch between daemons using the daemon selector.

## Building plugin examples

To build every plugin in this `plugins/` directory that has its own build.sh or
CMakeLists.txt use `build.sh` script (`build.bat` on Windows).

#### Usage

```bash
./build.sh                          # build every discoverable plugin
./build.sh --clean                  # wipe each plugin's build dir first
./build.sh --debug                  # CMAKE_BUILD_TYPE=Debug
./build.sh --release                # CMAKE_BUILD_TYPE=Release (default)
./build.sh --keep-going             # don't stop on the first failure
./build.sh --only agent_receptacle  # build only this plugin (repeatable)
./build.sh --skip llm_bridge        # skip this plugin (repeatable)
./build.sh --skip-tests             # don't compile or run plugin tests

Options:
    --clean           Remove each plugin build directory before configuring.
    --debug           Build with CMAKE_BUILD_TYPE=Debug.
    --release         Build with CMAKE_BUILD_TYPE=Release (default).
    --keep-going      Do not stop after the first plugin failure; report all
                      failures and exit non-zero at the end if any failed.
    --only NAME       Only build plugin NAME. Repeatable.
    --skip NAME       Skip plugin NAME. Repeatable.
    --skip-tests      Do not compile or run plugin tests.
    --list            Print the discovered plugin list (with their build
                      strategy) and exit without building.
    -h, --help        Show this help.

Examples:
    ./build.sh --clean
    ./build.sh --debug --only template
    ./build.sh --keep-going --skip llm_bridge
```

## Y Remote

Y Remote wraps a terminal program without changing it. For example:

```bash
yagent run --name claude --sessions ID -- claude
```

`yagent run` picks a profile for the program or falls back to `generic`.
Override the profile with `--profile`. `--name` sets the chat name, here
`/claude`.

From scripts, use `yagent notify` for updates and `yagent ask` for questions.
Exit 0 means **answered**, not approved. Check `selected` in the JSON result.

The [Y Remote guide](plugins/remote/README.md) covers modes, phone commands
and scripting; the [profiles reference](plugins/remote/profiles/README.md)
lists the supported programs.

## LLM bridge and y-news

Install the [LLM bridge](plugins/llm_bridge/README.md) with `--with bridge`.
Enter the endpoint, model and optional API key, then send `/chat hello`.
Add `--with news` for [y-news](plugins/y-news/README.md) digests and alerts
via `/ynews`. Without the bridge, only local MCP clients can use y-news.

## The Vault

The Data Vault runs a second daemon (`yagentd-vault`). Its receptacle plugin
checks and logs tool requests from the bridge (the Analyst) over a separate
paired session. API keys stay on the Vault host. Try `/agent` followed by
a question from the phone. It can run on the same or a different machine than
the bridge.

`install-vault.py` sets it up beside the bridge and can reuse the host's
credential. Across two machines, `install-vault.py --remote-analyst` on the
Vault host prints an invitation, and `install-vault.py --analyst-join LINK`
on the bridge host accepts it. To upgrade, run it again: it updates the
handlers and their packages and keeps the paired session and your Vault
settings.

Choose sample handlers with `--handlers market,news` (default: all five;
`--handlers none` for echo only). Modify `plugins/agent_receptacle/handlers/`
or add your own `handler.json`. See the [Vault guide](plugins/agent_receptacle/README.md)
for tool policies. `install-vault.py --uninstall` removes the Vault; add
`--purge` to delete its keys, configuration and handler environments too.

## Write your own plugin

Start with `plugins/template/` (C++) or `plugins/echo/` (Python). Follow the
[plugin guide](docs/PLUGIN_SDK.md) to build, register and bind your plugin.
Any language can use the [local socket protocol](docs/PLUGIN_PROTOCOL.md).

## Troubleshooting

| Symptom | What to check |
|---|---|
| `yagent` cannot reach the daemon | In a new terminal (on Linux, after logging in again or `. /etc/profile.d/yagent.sh`), run `yagent ping`. See [Where things go](#where-things-go). |
| The installer rejects the credential | The whole line from the email is needed. If your mail app wraps it, save it to a file and pass `--credentials FILE`. |
| The daemon fails to start | The Console's **Services** tab and the daemon log show why. Check the credential and the network connection. |
| The credential expires soon | The Console's **General** tab and `yagent service status` show the date. [Renew](#installer-options) it from 10 days before. |
| No QR code appears | Open `y-console` and choose **Sessions → New Session**. For terminal pairing, use `--pair-in-terminal`. |
| The log says "no relay node accepted the request" | Check for an expired, revoked or incomplete credential. Rerun the installer with the full or [renewed](#installer-options) credential. |
| The QR code is unreadable | Create the session in the Console, or add `--ascii` to the installer (`--mode ascii` for `yagent session new`). |
| Plain text goes to the model | `/bind shell` (or another agent's name) from the paired chat sends plain text to that Y Remote agent; `/unbind` sends it back. |
| `yagent run` asks for `--sessions` | Choose the intended phone from `yagent session list`. This also applies when the phone hasn't registered for push. |
| A program asks for a password | Answer its card, or type it on the computer. An ordinary message is not typed into a password prompt. What you send stays in the phone's chat history. |

## License

The Y-Agent License 1.0 is in `LICENSE`, with a summary in `COPYRIGHT`.
Network access requires a valid credential and is governed by the
[Terms of Use](https://y-communications.com/terms.html).

## Support

Feedback and issues: support@y-communications.com.
