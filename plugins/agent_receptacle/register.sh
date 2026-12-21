#!/usr/bin/env bash
# Provision the y-agent-receptacle plugin against a running yagentd.
#
#   1. Resolve the `yagent` CLI (auto-detected; YAGENT=/path overrides).
#   2. Call `yagent plugin register y-agent-receptacle` for a fresh token.
#   3. Write {id, token} into the per-platform config dir at 0600.
#   4. Print follow-up commands. With --run, exec the binary immediately.
#
# Prereqs:
#   * yagentd is running (build/install from desktop/agent/).
#   * y-agent-receptacle has been built (cmake --build build -j here).

set -euo pipefail

PLUGIN_ID="y-agent-receptacle"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Locate the plugin binary. Two layouts are supported, matching the daemon's
# installer: a source tree that was built here (build/y-agent-receptacle) and an SDK
# package that ships the prebuilt binary (bin/y-agent-receptacle). A locally built binary
# wins so an edit-build-run loop does not silently keep running the shipped
# one. Override with Y_AGENT_RECEPTACLE_BIN=/path/to/y-agent-receptacle.
if [[ -n "${Y_AGENT_RECEPTACLE_BIN:-}" ]]; then
    BIN="${Y_AGENT_RECEPTACLE_BIN}"
elif [[ -x "$SCRIPT_DIR/build/y-agent-receptacle" ]]; then
    BIN="$SCRIPT_DIR/build/y-agent-receptacle"
elif [[ -x "$SCRIPT_DIR/../../bin/y-agent-receptacle" ]]; then
    # SDK package: one bin/ at the package root holds every runtime binary.
    BIN="$SCRIPT_DIR/../../bin/y-agent-receptacle"
else
    # Pre-consolidation SDK archives kept it beside the plugin source.
    BIN="$SCRIPT_DIR/bin/y-agent-receptacle"
fi
RUN_AFTER=false
WITH_FILES=true
# Each example handler: auto = wire if its venv has `mcp` installed.
WITH_MARKET=auto
WITH_NEWS=auto
WITH_FORECAST=auto
WITH_CORRELATE=auto
WITH_WATCH_EVAL=auto

usage() {
    cat <<USAGE
Usage: $(basename "$0") [--run] [--id <plugin_id>] [handler flags...]
  --run                 Provision AND start the plugin in the foreground.
  --id <id>             Use a custom plugin id (default: $PLUGIN_ID).
  --without-files       Skip the default 'files' MCP backend.

Example Vault handlers (auto-enabled if their venv has 'mcp' installed):
  --with-market | --without-market         D1: OHLCV (CoinGecko + Yahoo)
  --with-news | --without-news             D2: RSS headlines
  --with-forecast | --without-forecast     D3: price forecast (naive/Prophet)
  --with-correlate | --without-correlate   D4: news↔price + sentiment
  --with-watch-eval | --without-watch-eval Universal alert evaluator (D5)

ENV
  YAGENT          Override path to the yagent CLI (default: auto-detect).
  Y_AGENT_RECEPTACLE_BIN  Override path to the y-agent-receptacle binary.
  YAGENT_SOCKET   Override the daemon CLI socket path.
  MCP_FILESYSTEM_SERVER  Local filesystem MCP executable (default: mcp-server-filesystem in PATH).
  MCP_FILESYSTEM_ROOT    Directory exposed to the filesystem MCP server (default: ~/shared).
  <NAME>_MCP_PYTHON     Python interpreter override for any handler (e.g. MARKET_MCP_PYTHON).
USAGE
    exit 1
}

json_escape() {
        printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --run)               RUN_AFTER=true; shift ;;
        --id)                PLUGIN_ID="$2"; shift 2 ;;
        --without-files)     WITH_FILES=false; shift ;;
        --with-market)       WITH_MARKET=true; shift ;;
        --without-market)    WITH_MARKET=false; shift ;;
        --with-news)         WITH_NEWS=true; shift ;;
        --without-news)      WITH_NEWS=false; shift ;;
        --with-forecast)     WITH_FORECAST=true; shift ;;
        --without-forecast)  WITH_FORECAST=false; shift ;;
        --with-correlate)    WITH_CORRELATE=true; shift ;;
        --without-correlate) WITH_CORRELATE=false; shift ;;
        --with-watch-eval)   WITH_WATCH_EVAL=true; shift ;;
        --without-watch-eval) WITH_WATCH_EVAL=false; shift ;;
        -h|--help)           usage ;;
        *) echo "unknown arg: $1" >&2; usage ;;
    esac
done

# Resolve yagent CLI.
if [[ -z "${YAGENT:-}" ]]; then
    if command -v yagent >/dev/null 2>&1; then
        YAGENT="$(command -v yagent)"
    elif [[ -x "$SCRIPT_DIR/../../agent/build/yagent" ]]; then
        YAGENT="$SCRIPT_DIR/../../agent/build/yagent"
    elif [[ -x "$SCRIPT_DIR/../../bin/yagent" ]]; then
        YAGENT="$SCRIPT_DIR/../../bin/yagent"
    else
        echo "error: yagent CLI not found." >&2
        echo "       Set YAGENT=/path/to/yagent or build agent first." >&2
        exit 1
    fi
fi
echo "using yagent: $YAGENT"

if [[ ! -x "$BIN" ]]; then
    echo "error: y-agent-receptacle binary not found at $BIN" >&2
    echo "       Looked in $SCRIPT_DIR/build/, $SCRIPT_DIR/../../bin/ and $SCRIPT_DIR/bin/." >&2
    echo "       Build first:" >&2
    echo "         cd $SCRIPT_DIR && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j" >&2
    exit 1
fi

MCP_FILESYSTEM_ROOT="${MCP_FILESYSTEM_ROOT:-$HOME/shared}"
MCP_FILESYSTEM_AVAILABLE=true
if [[ -z "${MCP_FILESYSTEM_SERVER:-}" ]]; then
    if command -v mcp-server-filesystem >/dev/null 2>&1; then
        MCP_FILESYSTEM_SERVER="$(command -v mcp-server-filesystem)"
    else
        MCP_FILESYSTEM_SERVER="mcp-server-filesystem"
        MCP_FILESYSTEM_AVAILABLE=false
    fi
else
    if command -v "$MCP_FILESYSTEM_SERVER" >/dev/null 2>&1; then
        MCP_FILESYSTEM_SERVER="$(command -v "$MCP_FILESYSTEM_SERVER")"
    elif [[ ! -x "$MCP_FILESYSTEM_SERVER" ]]; then
        echo "error: MCP_FILESYSTEM_SERVER is not executable: $MCP_FILESYSTEM_SERVER" >&2
        exit 1
    fi
fi
MCP_FILESYSTEM_SERVER_JSON="$(json_escape "$MCP_FILESYSTEM_SERVER")"
MCP_FILESYSTEM_ROOT_JSON="$(json_escape "$MCP_FILESYSTEM_ROOT")"

# --- Example handler probing --------------------------------------------------
#
# Each handler is a Python MCP server under handlers/<slug>_mcp/ with a
# server.py launcher. We auto-enable when:
#   * the launcher exists,
#   * a Python interpreter is found (env override → .venv → PATH),
#   * that interpreter can `import mcp` (the FastMCP package).
#
# Implemented without bash 4 associative arrays so this script runs on
# stock macOS bash 3.2.

# resolve_handler_python <slug-upper>
# Echoes the interpreter path (env override > .venv > PATH) or empty.
resolve_handler_python() {
    local SLUG_UP="$1"
    local slug_lc; slug_lc="$(printf '%s' "$SLUG_UP" | tr '[:upper:]' '[:lower:]')"
    local dir="$SCRIPT_DIR/handlers/${slug_lc}_mcp"
    local override_var="${SLUG_UP}_MCP_PYTHON"
    local override
    override="$(eval "printf '%s' \"\${$override_var:-}\"")"
    if [[ -n "$override" ]]; then
        printf '%s' "$override"
    elif [[ -x "$dir/.venv/bin/python3" ]]; then
        printf '%s' "$dir/.venv/bin/python3"
    elif command -v python3 >/dev/null 2>&1; then
        command -v python3
    fi
}

# handler_available <slug>  → "true" or "false" via $?
handler_available() {
    local slug="$1"
    local dir="$SCRIPT_DIR/handlers/${slug}_mcp"
    [[ -f "$dir/server.py" ]] || return 1
    local py
    py="$(resolve_handler_python "$(printf '%s' "$slug" | tr '[:lower:]' '[:upper:]')")"
    [[ -n "$py" ]] || return 1
    "$py" -c "import mcp" >/dev/null 2>&1
}

# manifest_name <handler.json> → echoes the "name" field, or empty.
# Used so the symlink name inside handlers.d/ matches the manifest's
# advertised name rather than the directory slug — they happen to agree
# for the five in-tree handlers today, but the manifest stays source of
# truth so a future handler with a divergent slug just works.
manifest_name() {
    local manifest="$1"
    [[ -f "$manifest" ]] || return 1
    python3 -c '
import json, sys
try:
    with open(sys.argv[1]) as f:
        print(json.load(f).get("name", ""), end="")
except Exception:
    pass
' "$manifest" 2>/dev/null
}

# Capture the operator's pre-resolution choice (auto|true|false) before we
# clobber `auto` so the post-write summary can distinguish "probe failed"
# (auto → false) from "operator opted out" (--without-X → false).
for pair in market:WITH_MARKET news:WITH_NEWS forecast:WITH_FORECAST correlate:WITH_CORRELATE watch_eval:WITH_WATCH_EVAL; do
    var="${pair#*:}"
    eval "${var}_ORIGINAL=\"\$$var\""
done

# Resolve auto → true/false per handler.
for pair in market:WITH_MARKET news:WITH_NEWS forecast:WITH_FORECAST correlate:WITH_CORRELATE watch_eval:WITH_WATCH_EVAL; do
    slug="${pair%%:*}"; var="${pair#*:}"
    cur="$(eval "printf '%s' \"\$$var\"")"
    if [[ "$cur" == "auto" ]]; then
        if handler_available "$slug"; then
            eval "$var=true"
        else
            eval "$var=false"
        fi
    fi
done

# Build the comma-joined servers JSON. Post-P4 this only emits the inline
# `files` entry — example handlers are now drop-in via handlers.d/ symlinks
# (handled below, after the config is written). The C++ loader merges those
# manifests into `mcp.call.servers[]` at startup, after this inline list.
build_servers_json() {
    if $WITH_FILES; then
        cat <<JSON
        { "name": "files", "transport": "stdio",
            "command": ["$MCP_FILESYSTEM_SERVER_JSON", "$MCP_FILESYSTEM_ROOT_JSON"],
            "tool_allowlist": ["read_text_file", "list_directory", "search_files", "get_file_info", "list_allowed_directories"],
            "tool_denylist":  ["write_file", "edit_file", "create_directory", "move_file"] }
JSON
    fi
}

# Default server: prefer files. Otherwise pick the first example handler that's
# going to be symlinked — the C++ loader registers its manifest by `name`,
# which matches the slug for all five in-tree handlers today.
if $WITH_FILES; then
    DEFAULT_SERVER_NAME="files"
elif [[ "$WITH_MARKET"    == "true" ]]; then DEFAULT_SERVER_NAME="market"
elif [[ "$WITH_NEWS"      == "true" ]]; then DEFAULT_SERVER_NAME="news"
elif [[ "$WITH_FORECAST"  == "true" ]]; then DEFAULT_SERVER_NAME="forecast"
elif [[ "$WITH_CORRELATE" == "true" ]]; then DEFAULT_SERVER_NAME="correlate"
else DEFAULT_SERVER_NAME=""
fi
DEFAULT_SERVER_JSON="$(json_escape "$DEFAULT_SERVER_NAME")"
SERVERS_JSON="$(build_servers_json)"

# Alerts wires up iff the universal watch evaluator is available.
# The evaluator handler internally reuses market_mcp + news_mcp, so we
# don't gate on those directly any more.
if [[ "$WITH_WATCH_EVAL" == "true" ]]; then
    ALERTS_ENABLED_JSON="true"
else
    ALERTS_ENABLED_JSON="false"
fi

# Config file location (mirrors y-llm-bridge convention).
case "$(uname -s)" in
    Darwin) CONFIG_DIR="$HOME/Library/Application Support/com.ycomm.y-agent-receptacle" ;;
    *)      CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/y-agent-receptacle" ;;
esac
CONFIG_FILE="$CONFIG_DIR/config.json"

echo
echo "==> Registering plugin '$PLUGIN_ID' with the daemon..."
if ! REGISTER_OUT=$("$YAGENT" plugin register "$PLUGIN_ID" \
        --desc "y-agent-receptacle (capability envelope router)" 2>&1); then
    echo "error: yagent plugin register failed:" >&2
    echo "$REGISTER_OUT" >&2
    exit 1
fi
echo "$REGISTER_OUT"

# Parse the token from the CLI output (same awk pattern as y-template).
TOKEN=$(printf '%s\n' "$REGISTER_OUT" | awk '
    /Token/ { want_token = 1; next }
    want_token && /^[[:space:]]*$/ { next }
    want_token { gsub(/^[[:space:]]+|[[:space:]]+$/, ""); print; exit }
')
if [[ -z "$TOKEN" ]]; then
    echo "error: could not parse token from yagent output" >&2
    exit 1
fi

mkdir -p "$CONFIG_DIR"
if $WITH_FILES; then
    mkdir -p "$MCP_FILESYSTEM_ROOT"
fi
umask 077
cat > "$CONFIG_FILE" <<JSON
{
  "id":    "$PLUGIN_ID",
  "token": "$TOKEN",
  "daemon_socket": "auto",

  "logging": { "level": "info" },

  "lane_workers": 4,

  "policy": {
    "global_tool_ceiling":      [],
    "always_require_approval":  ["shell.request", "payment.intent"],
    "approval_ttl_seconds":     600,
    "max_pending":              256
  },

  "allowed_passthrough_vars": [
    "FORECAST_BACKEND",
    "WATCH_EVAL_MCP_OFFLINE"
  ],

  "capabilities": {
    "echo":   { "enabled": true  },
    "custom": { "enabled": false },

    "alerts": {
      "enabled":                ${ALERTS_ENABLED_JSON},
      "evaluator_server":       "watch_eval",
      "evaluator_tool":         "evaluate_watches",
      "eval_interval_seconds":  30,
      "max_active_per_session": 32,
      "eval_lookback_hours":    24,
      "eval_interval_bars":     "1h"
    },


    "mcp.call": {
      "enabled":         true,
      "default_server":  "$DEFAULT_SERVER_JSON",
      "enable_wrappers": true,
            "call_timeout_seconds": 600,
      "max_result_bytes":     1048576,
      "servers": [
$SERVERS_JSON
      ]
    }
  }
}
JSON
chmod 600 "$CONFIG_FILE"
echo "==> Wrote $CONFIG_FILE (0600)"
if $WITH_FILES && ! $MCP_FILESYSTEM_AVAILABLE; then
    cat <<WARNING

warning: filesystem MCP server was not found in PATH.
         The receptacle will still register /mcp.call, /tools, and /call,
         but the default 'files' backend will return server_unavailable until
         you install one or set MCP_FILESYSTEM_SERVER=/path/to/server.
         No MCP server was downloaded automatically.
WARNING
fi

# ---------------------------------------------------------------------------
# Drop-in handler materialization (P4).
#
# For each handler slug we either:
#   * wanted=true  → ensure handlers.d/<manifest-name> is a symlink to the
#                    in-tree handlers/<slug>_mcp/ dir (replace stale targets).
#   * wanted=false → remove any pre-existing symlink we created on a prior run.
#
# Idempotent: no-op if the link already points where we want it. Refuses to
# delete non-symlinks (operator may have placed a real handler dir there).
# ---------------------------------------------------------------------------
HANDLERS_D="$CONFIG_DIR/handlers.d"
mkdir -p "$HANDLERS_D"

for pair in market:WITH_MARKET news:WITH_NEWS forecast:WITH_FORECAST correlate:WITH_CORRELATE watch_eval:WITH_WATCH_EVAL; do
    slug="${pair%%:*}"; var="${pair#*:}"
    wanted="$(eval "printf '%s' \"\$$var\"")"
    original="$(eval "printf '%s' \"\$${var}_ORIGINAL\"")"
    dir="$SCRIPT_DIR/handlers/${slug}_mcp"
    manifest="$dir/handler.json"
    label="${slug}_mcp"

    if [[ ! -f "$manifest" ]]; then
        if [[ "$wanted" == "true" ]]; then
            echo "warning: --with-$slug requested but $manifest is missing — skipping" >&2
        fi
        continue
    fi

    name="$(manifest_name "$manifest")"
    if [[ -z "$name" ]]; then
        echo "warning: $manifest: cannot read 'name' field — skipping" >&2
        continue
    fi
    link="$HANDLERS_D/$name"

    if [[ "$wanted" == "true" ]]; then
        if [[ -L "$link" ]]; then
            target="$(readlink "$link")"
            if [[ "$target" == "$dir" ]]; then
                echo "==> handlers.d/$name: ok (-> $dir)"
            else
                rm "$link"
                ln -s "$dir" "$link"
                echo "==> handlers.d/$name: retargeted -> $dir (was -> $target)"
            fi
        elif [[ -e "$link" ]]; then
            echo "warning: $link exists but is not a symlink — leaving as-is" >&2
        else
            ln -s "$dir" "$link"
            echo "==> handlers.d/$name: linked -> $dir"
        fi
        py="$(resolve_handler_python "$(printf '%s' "$slug" | tr '[:lower:]' '[:upper:]')")"
        echo "    python:   ${py:-python3}"
    else
        # wanted=false: remove only symlinks WE would have created. Never
        # rm a real directory the operator may have dropped in.
        if [[ -L "$link" ]]; then
            target="$(readlink "$link")"
            if [[ "$target" == "$dir" ]]; then
                rm "$link"
                echo "==> handlers.d/$name: unlinked"
            else
                echo "==> handlers.d/$name: leaving foreign symlink alone (-> $target)"
            fi
        fi
        # Diagnostics so the operator knows why this didn't get wired.
        if [[ "$original" == "auto" ]]; then
            cat <<NOTE

note: handler $label is present at $dir
      but its 'mcp' Python dep was not found. To enable:
          cd $dir
          python3 -m venv .venv && . .venv/bin/activate
          pip install -r requirements.txt
      then re-run this script (or pass --with-${slug}).
NOTE
        else
            echo "==> handlers.d/$name: skipped (--without-$slug)"
        fi
    fi
done

cat <<INSTRUCTIONS

==> Next steps

Start the plugin in another terminal (or re-run with --run):

    $BIN

Send a test envelope from a paired peer (the receptacle exposes /echo,
/mcp.call, /tools and /call by default):

    /echo {"protocol":"y-agent/1","message_id":"m1","capability":"echo","content_type":"application/json","payload":"eyJoZWxsbyI6IndvcmxkIn0="}

Or bind the session to the receptacle so any inbound message is treated as an envelope:

    $YAGENT session bind <session-id> $PLUGIN_ID

Daemon-side admin:

    $YAGENT session list
    $YAGENT plugin show $PLUGIN_ID
    $YAGENT plugin token rotate $PLUGIN_ID   # then re-run this script

INSTRUCTIONS

if $RUN_AFTER; then
    echo "==> Starting $PLUGIN_ID (Ctrl-C to stop)..."
    exec "$BIN"
fi
