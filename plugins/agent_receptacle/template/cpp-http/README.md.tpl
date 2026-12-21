# {{NAME}}_mcp — y-agent-receptacle MCP handler (C++ / HTTP)

Scaffolded with `yagent-receptacle-handler new --template cpp-http --name {{NAME}}`.
Generated on {{YEAR}}.

## Quick start

```bash
# 1. Build (fetches cpp-httplib + nlohmann/json via CMake at configure time)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# 2. Smoke test in isolation (no receptacle needed)
tests/smoke.sh

# 3. Validate the manifest
yagent-receptacle-handler validate .

# 4. Start the server and keep it running: the receptacle connects to the
#    manifest's `url` and does not start HTTP servers itself
build/{{NAME}}_mcp --port 8731

# 5. In another terminal, link it into handlers.d/ (once per machine), then
#    reload or restart the receptacle
yagent-receptacle-handler add .
```

## Layout

| File              | Purpose                                                            |
|-------------------|--------------------------------------------------------------------|
| `handler.json`    | Manifest the receptacle reads. Lists tools, transport, port.       |
| `CMakeLists.txt`  | Pulls cpp-httplib + nlohmann/json via FetchContent. No system deps.|
| `src/main.cpp`    | The MCP server. Add tools by extending `kTools` + `handle_tools_call()`. |
| `tests/smoke.sh`  | Build + initialize/list/call round-trip via curl.                  |

## Adding a tool

1. Add an entry to the `kTools` JSON array in `src/main.cpp` — name,
   description, JSON-Schema for inputs.
2. Add a branch in `handle_tools_call()` that runs your logic and
   returns a `result_envelope` with `content` shaped as MCP expects.
3. Add the tool name to `handler.json`'s `tool_allowlist` so the
   receptacle lets peers reach it.
4. Re-run `tests/smoke.sh`.

## Port assignment

The server listens on port `8731` and the manifest's `url` names it. If that
port is taken on your machine, change both to the same free port.

## Gotchas

- The server writes diagnostic messages to **stderr**; stdout is unused for
  HTTP transport.
- `handle_mcp` is called on cpp-httplib's worker thread pool. If your
  tool maintains shared state, guard it with a `std::mutex`.
- Heavy/blocking tools should respect timeouts — the receptacle bounds
  each call by `mcp.call.call_timeout_seconds`.
