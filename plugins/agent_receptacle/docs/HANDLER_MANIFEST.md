# Handler manifest (`handler.json`)

A handler manifest describes an MCP server, so that the receptacle can find
it and use it without being rebuilt. Each handler directory contains one file
named `handler.json`. The receptacle loads every `handlers.d/*/handler.json`
in its config directory. The JSON Schema is in
`template/handler.schema.json`.

## Example

```json
{
    "manifest_version": 1,
    "name": "forecast",
    "description": "Price forecast for one symbol.",
    "language": "python",
    "transport": "stdio",
    "command": {
        "argv": [
            "${PYTHON}",
            "${HANDLER_DIR}/server.py"
        ],
        "env": {
            "FORECAST_BACKEND": "${FORECAST_BACKEND:-naive}"
        }
    },
    "requirements": {
        "venv": ".venv",
        "requirements_file": "requirements.txt"
    },
    "tools": [
        {
            "name": "predict",
            "description": "Forecast a price."
        },
        {
            "name": "score",
            "description": "Compare past forecasts with actual prices."
        }
    ],
    "tool_allowlist": [
        "predict",
        "score"
    ],
    "enabled_by_default": true
}
```

## Fields

| Field | Type | Required | Notes |
|---|---|---|---|
| `manifest_version` | int | yes | Must be `1`. |
| `name` | string | yes | A unique name: a lowercase letter, then lowercase letters, digits or `_`, up to 64 characters. Peers select the server by this name. |
| `description` | string | no | A one-line summary. |
| `language` | string | no | For information only (`python`, `c++`, `node`, ...). |
| `transport` | string | yes | `"stdio"` or `"http"`. |
| `command.argv` | [string] | for `stdio` | The program to start and its arguments. Variables are expanded (see below). |
| `command.env` | {string: string} | no | Extra environment variables for the program. Variables are expanded in the values. |
| `url` | string | for `http` | The endpoint of a server that you run. |
| `requirements` | object | no | Python details; see below. |
| `tools` | [{`name`, `description`}] | no | A catalogue for people to read. It doesn't control access. |
| `tool_allowlist` | [string] | no | The tools peers may call. If it is empty, every tool is allowed, subject to the denylist and the policy. |
| `tool_denylist` | [string] | no | Tools that are always refused. The denylist wins over the allowlist. |
| `enabled_by_default` | bool | no | Default `true`. The `handlers` block in `config.json` overrides it. |

The receptacle starts `stdio` handlers itself. It doesn't start `http`
servers: keep yours running, and the receptacle sends requests to `url`.

### `requirements`

| Field | Notes |
|---|---|
| `venv` | The virtual environment, relative to the handler directory. `${PYTHON}` uses it if it exists. |
| `requirements_file` | The pip requirements file that `setup_handler.py` installs. Default: `requirements.txt`. |
| `import_probe` | The module that `setup_handler.py` imports to check the environment. Default: `mcp.server.fastmcp`. |
| `python` | For information: the supported Python versions. |

`handlers/setup_handler.py` creates or updates the environment; the
[handlers guide](../handlers/README.md#adding-a-handler) shows how to run it.

## Variables

Variables are expanded when the receptacle loads the manifest. Nothing is
passed through a shell.

| Variable | Expands to |
|---|---|
| `${HANDLER_DIR}` | The absolute path of the handler directory. |
| `${PYTHON}` | The interpreter in `requirements.venv` (`bin/python3`, or `Scripts\python.exe` on Windows). If there is none, `python3` from `PATH` (on Windows `python`, `python3` or `py`). |
| `${VAR}` | The receptacle's environment variable `VAR`, or an empty string if it isn't set. It is an error if `VAR` isn't allowed. |
| `${VAR:-default}` | `VAR`, or `default` if `VAR` is empty, isn't set or isn't allowed. |

A manifest can expand a variable only if `allowed_passthrough_vars` in
`config.json` lists it. The list limits only what the manifest expands: a
`stdio` handler inherits the receptacle's whole environment, so link only
handlers you trust.

## Tool gating

A `tools/call` request must pass these checks, in order. An empty list
doesn't restrict anything.

1. `tool_denylist`: a listed tool is always refused.
2. `policy.global_tool_ceiling` in `config.json`: applies to every handler.
3. `tool_allowlist`: the tool must be on it.
4. The envelope's `allowed_tools`: the peer can narrow the tools further, but
   never add to them.

A refused tool never reaches the server. If you don't want a handler at all,
don't link it into `handlers.d/`.

## Overrides in `config.json`

```jsonc
{
    "handlers": {
        "market": {
            "enabled": true
        },
        "news": {
            "enabled": false
        }
    },
    "allowed_passthrough_vars": [
        "FORECAST_BACKEND"
    ]
}
```

- Without an entry, the manifest's `enabled_by_default` decides.
- `enabled: false` skips the handler. `enabled: true` turns it on.
- You can also define a server directly in `capabilities."mcp.call".servers`.
  If a manifest has the same name, the manifest wins and the receptacle logs a
  warning.

## Errors

A bad manifest stops the receptacle from starting, with an error of the form
`path/to/handler.json: <reason>`:

- an unknown `manifest_version`, or a missing required field
- `stdio` without `command.argv`, or `http` with neither `url` nor `command`
- two manifests with the same `name`
- a variable that can't be resolved, such as `${PYTHON}` with no interpreter
  to use, or `${VAR}` for a variable that isn't allowed

On a reload, the receptacle logs the error and keeps its current handlers. An
entry in `handlers.d/` that is a broken link, isn't a directory or has no
`handler.json` is skipped with a warning in the log.

## Testing a handler

```bash
yagent-receptacle-handler validate ./my_handler   # check the manifest
yagent-receptacle-handler test     ./my_handler   # stdio: start it, initialize it, list its tools
yagent-receptacle-handler add      ./my_handler   # link it into handlers.d/
```

Then [reload the receptacle](../README.md#install).
