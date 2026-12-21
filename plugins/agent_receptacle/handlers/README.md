# Vault handlers

The example handlers for the [Vault](../README.md). Each `*_mcp/` directory
is a small MCP server with a `handler.json`
[manifest](../docs/HANDLER_MANIFEST.md). The receptacle starts it as a child
process, and peers reach it through `mcp.call`.

```
handlers/
├── market_mcp/      price bars (CoinGecko and Yahoo Finance)
├── news_mcp/        headlines from RSS feeds
├── forecast_mcp/    price forecasts (naive or Prophet)
├── correlate_mcp/   which headlines go with a price move
└── watch_eval_mcp/  evaluates the watches behind alerts
```

The receptacle stores watches and delivers alerts. `watch_eval_mcp` decides
when a watch fires, so you can add alert conditions in Python.

## Adding a handler

`yagent-receptacle-handler` creates a handler from a template, checks its
manifest and links it into `handlers.d/`. Python handlers need Python 3.11 or
later. On macOS or Linux, run these from `plugins/agent_receptacle/`:

```bash
# Create a handler from the python-stdio template
./bin/yagent-receptacle-handler new --template python-stdio \
    --name vault_db ~/dev

# Create its virtual environment and install its requirements.txt
python3.11 handlers/setup_handler.py ~/dev/vault_db_mcp

# Test it on its own
~/dev/vault_db_mcp/.venv/bin/python3 ~/dev/vault_db_mcp/tests/smoke.py

# Link it into handlers.d/ (macOS)
./bin/yagent-receptacle-handler add ~/dev/vault_db_mcp

# Link it into handlers.d/ (Linux)
sudo ./bin/yagent-receptacle-handler --config-dir /etc/y-agent-receptacle \
    add ~/dev/vault_db_mcp
```

On Windows, run these from the SDK folder in an elevated prompt:

```powershell
py plugins\agent_receptacle\bin\yagent-receptacle-handler new --template python-stdio --name vault_db $HOME\dev
py plugins\agent_receptacle\handlers\setup_handler.py $HOME\dev\vault_db_mcp
& "$HOME\dev\vault_db_mcp\.venv\Scripts\python.exe" "$HOME\dev\vault_db_mcp\tests\smoke.py"
py plugins\agent_receptacle\bin\yagent-receptacle-handler --config-dir "$env:ProgramData\Y-agent\y-agent-receptacle" add $HOME\dev\vault_db_mcp
```

Then [reload the receptacle](../README.md#install). Keep the handler where the
account that runs the receptacle can read it. To call it, name it in
`params._server`, for example `{"name": "snapshot", "_server": "market"}`.

## Running the example handlers

`install-vault.py` installs all five on every platform (`--handlers` selects
which). It creates each virtual environment and links the handler into
`handlers.d/`. Run it again to update the handlers and their packages.
Packages you added yourself are kept, unless the environment has to be
recreated for another Python version.

To run one by hand, from this directory:

```bash
python3.11 setup_handler.py market_mcp              # any Python 3.11+
cd market_mcp && . .venv/bin/activate
python3 server.py                                   # MCP on stdin and stdout
python3 tests/smoke.py                              # a test call; needs network
```

On Windows, run the script with `py`, activate the environment with
`.venv\Scripts\activate` and use `python` for `python3`.

Each handler's README lists its environment variables. An installed handler
inherits them from the receptacle's environment. On Linux, for example, add
them with `sudo systemctl edit y-agent-receptacle` and restart the service:

```ini
[Service]
Environment=MARKET_MCP_CACHE_TTL_SEC=120
```

## Conventions

- **One MCP server per handler directory.** Each server is its own process and
  shares no state with the others.
- **Prefer stdio.** The receptacle starts and stops a stdio server. Use HTTP
  for a server you run yourself, such as a model server that other local tools
  also use.
- **Return dicts that convert to JSON.** FastMCP turns them into text content;
  don't convert them to strings yourself.
- **Cache upstream calls in the data source**, not in the tool, so that
  concurrent calls share one request.
- **Give each handler a `.venv`.** `${PYTHON}` uses it. Without one it falls
  back to the system Python, which usually lacks the handler's packages.
