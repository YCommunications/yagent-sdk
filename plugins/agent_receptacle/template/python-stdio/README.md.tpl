# {{NAME}} — y-agent-receptacle MCP handler (Python / stdio)

Scaffolded with `yagent-receptacle-handler new --template python-stdio --name {{NAME}}`.
Generated on {{YEAR}}. Replace this file with whatever you want.

## Quick start

```bash
# 1. Set up the Python env declared in handler.json:requirements.venv
python3.11 -m venv .venv   # any Python 3.11+
.venv/bin/pip install -r requirements.txt

# 2. Verify the server works in isolation (no receptacle needed)
.venv/bin/python3 tests/smoke.py

# 3. Validate the manifest, then optionally test against the receptacle CLI
yagent-receptacle-handler validate .
yagent-receptacle-handler test     .

# 4. Install into handlers.d/ (operator step, run once per machine)
yagent-receptacle-handler add .
# then reload or restart the receptacle
```

## Layout

| File                    | Purpose                                                        |
|-------------------------|----------------------------------------------------------------|
| `handler.json`          | Manifest the receptacle reads. Lists tools, transport, venv.   |
| `server.py`             | The MCP server. Add `@mcp.tool()` functions here.              |
| `requirements.txt`      | Pinned Python deps; consumed by `.venv` setup.                 |
| `tests/smoke.py`        | Offline initialize + tools/list + tools/call round-trip check. |

## Adding a tool

```python
@mcp.tool()
def my_tool(text: str, count: int = 1) -> str:
    """One-line summary — becomes the tool description.

    Longer doc — peers see this in tools/list. Type hints become the
    JSON Schema; docstrings become the description.
    """
    return text * count
```

Then add `"my_tool"` to `handler.json`'s `tool_allowlist` so the
receptacle permits peers to call it. Re-run `tests/smoke.py` to verify.

## Gotchas

- Print/log only to **stderr** — stdout is the JSON-RPC channel. The
  FastMCP framework already routes Python's `logging` to stderr; just
  don't add bare `print()` calls.
- Keep tool functions side-effect-free where possible. The receptacle
  may retry on transient transport errors.
- Long-running tools must respect cancellation (the daemon can cancel
  in-flight calls). For Python this means yielding to async; if a tool
  must block, keep it short.
