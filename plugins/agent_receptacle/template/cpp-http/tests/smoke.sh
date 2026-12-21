#!/usr/bin/env bash
# Offline smoke test for the {{NAME}}_mcp server.
#
# Builds the binary, launches it on an unused port, runs a minimal
# initialize + tools/list + tools/call exchange via curl, then shuts the
# server down. Exits 0 on success.
#
# Run this before installing the handler into handlers.d/ — it catches
# the common build/template-edit mistakes (linker errors, mis-typed tool
# name, JSON shape drift) without the receptacle in the loop.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HANDLER_DIR="$(cd "$HERE/.." && pwd)"
BUILD_DIR="${HANDLER_DIR}/build"
BIN="${BUILD_DIR}/{{NAME}}_mcp"

# 1. Build (idempotent).
if [[ ! -x "$BIN" ]]; then
    echo "==> configure"
    cmake -S "$HANDLER_DIR" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release >/dev/null
    echo "==> build"
    cmake --build "$BUILD_DIR" -j >/dev/null
fi
[[ -x "$BIN" ]] || { echo "FAIL: binary not built: $BIN" >&2; exit 1; }

# 2. Pick an ephemeral port. We try a few in case the default is taken.
PORT=""
for candidate in 8731 8732 8733 8734 18731; do
    if ! lsof -nP -iTCP:${candidate} -sTCP:LISTEN >/dev/null 2>&1; then
        PORT="$candidate"; break
    fi
done
[[ -n "$PORT" ]] || { echo "FAIL: no free port in candidate set" >&2; exit 1; }

# 3. Launch server in background.
"$BIN" --port "$PORT" &
PID=$!
trap 'kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true' EXIT

# 4. Wait for /healthz to come up (cap ~3 s).
for _ in 1 2 3 4 5 6 7 8 9 10 11 12; do
    if curl -fsS "http://127.0.0.1:${PORT}/healthz" >/dev/null 2>&1; then
        break
    fi
    sleep 0.25
done
curl -fsS "http://127.0.0.1:${PORT}/healthz" >/dev/null || {
    echo "FAIL: /healthz never came up" >&2; exit 1
}
echo "ok: /healthz"

# 5. initialize
resp="$(curl -fsS -H 'content-type: application/json' \
    -d '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"smoke","version":"0"}}}' \
    "http://127.0.0.1:${PORT}/mcp")"
echo "$resp" | python3 -c "import json,sys; j=json.loads(sys.stdin.read()); assert j['result']['serverInfo']['name']" \
    || { echo "FAIL: initialize: $resp" >&2; exit 1; }
echo "ok: initialize"

# 6. tools/list
resp="$(curl -fsS -H 'content-type: application/json' \
    -d '{"jsonrpc":"2.0","id":2,"method":"tools/list"}' \
    "http://127.0.0.1:${PORT}/mcp")"
echo "$resp" | python3 -c "
import json, sys
j = json.loads(sys.stdin.read())
names = [t['name'] for t in j['result']['tools']]
assert 'echo' in names, names
" || { echo "FAIL: tools/list missing 'echo': $resp" >&2; exit 1; }
echo "ok: tools/list"

# 7. tools/call echo
resp="$(curl -fsS -H 'content-type: application/json' \
    -d '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hello"}}}' \
    "http://127.0.0.1:${PORT}/mcp")"
echo "$resp" | python3 -c "
import json, sys
j = json.loads(sys.stdin.read())
assert j['result']['content'][0]['text'] == 'hello', j
" || { echo "FAIL: echo round-trip: $resp" >&2; exit 1; }
echo "ok: echo round-tripped"
echo "PASS"
