#!/usr/bin/env bash
# Provision the y-echo example plugin against a running yagentd.
#
# What this does
# --------------
#   1. Looks up the `yagent` CLI (auto-detected if you ran cmake --build
#      from agent/; otherwise pass YAGENT=/path/to/yagent).
#   2. Calls `yagent plugin register y-echo` to mint a fresh token.
#   3. Writes <token, plugin_id> into the plugin's local config file:
#        macOS — ~/Library/Application Support/com.ycomm.y-echo/config.json
#        Linux — ${XDG_CONFIG_HOME:-~/.config}/y-echo/config.json
#   4. Prints the paired sessions you can bind /echo to, plus the exact
#      one-line commands the phone user can type next.
#   5. With --run, immediately launches `python3 echo.py` in the foreground.
#
# Prerequisites
# -------------
#   * yagentd is running (see agent/ for build instructions).
#   * Python 3.9+ on PATH.

set -euo pipefail

PLUGIN_ID="y-echo"
PLUGIN_SKILL="echo"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PYTHON_PLUGIN="$SCRIPT_DIR/echo.py"
RUN_AFTER=false

usage() {
    cat <<USAGE
Usage: $0 [--run]
  --run    Provision AND start the plugin in the foreground.
ENV
  YAGENT       Override path to the yagent CLI (default: auto-detect).
  YAGENT_SOCKET   Override the daemon CLI socket path.
USAGE
    exit 1
}

for arg in "$@"; do
    case "$arg" in
        --run)     RUN_AFTER=true ;;
        -h|--help) usage ;;
        *) echo "unknown arg: $arg" >&2; usage ;;
    esac
done

# Resolve the yagent CLI binary.
if [[ -z "${YAGENT:-}" ]]; then
    if command -v yagent >/dev/null 2>&1; then
        YAGENT="$(command -v yagent)"
    elif [[ -x "$SCRIPT_DIR/../../agent/build/yagent" ]]; then
        YAGENT="$SCRIPT_DIR/../../agent/build/yagent"
    elif [[ -x "$SCRIPT_DIR/../../bin/yagent" ]]; then
        # Layout inside the SDK package (bin/ + plugins/echo).
        YAGENT="$SCRIPT_DIR/../../bin/yagent"
    else
        echo "error: yagent CLI not found." >&2
        echo "       Set YAGENT=/path/to/yagent or build agent first." >&2
        exit 1
    fi
fi
echo "using yagent: $YAGENT"

# Where the plugin will read its config.
case "$(uname -s)" in
    Darwin) CONFIG_DIR="$HOME/Library/Application Support/com.ycomm.y-echo" ;;
    *)      CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/y-echo" ;;
esac
CONFIG_FILE="$CONFIG_DIR/config.json"

# Provision (or re-provision — register replaces an existing entry's token).
echo
echo "==> Registering plugin '$PLUGIN_ID' with the daemon..."
if ! REGISTER_OUT=$("$YAGENT" plugin register "$PLUGIN_ID" --desc "echo example plugin" 2>&1); then
    echo "error: yagent plugin register failed:" >&2
    echo "$REGISTER_OUT" >&2
    exit 1
fi
echo "$REGISTER_OUT"

# Extract the token line (CLI prints it after the "Token" header and a blank line).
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
umask 077
cat > "$CONFIG_FILE" <<JSON
{
  "id": "$PLUGIN_ID",
  "token": "$TOKEN"
}
JSON
chmod 600 "$CONFIG_FILE"
echo "==> Wrote $CONFIG_FILE (0600)"

# Show current paired sessions for context.
echo
echo "==> Current sessions:"
"$YAGENT" session list || true

cat <<INSTRUCTIONS

==> Next steps

Start the plugin in another terminal (or re-run this script with --run):

    python3 $PYTHON_PLUGIN

Then, from the paired peer, type any of these:

    /skills         — see /$PLUGIN_SKILL in the available skills
    /bind $PLUGIN_SKILL    — bind this session to use /$PLUGIN_SKILL
    /$PLUGIN_SKILL hello!     — the plugin replies "hello!"
    /unbind         — remove this session's bindings

You can also manage bindings from the daemon side:

    $YAGENT session list
    $YAGENT session bind <session-id> $PLUGIN_ID --skill $PLUGIN_SKILL
    $YAGENT session unbind <session-id>
    $YAGENT plugin show $PLUGIN_ID
    $YAGENT plugin token rotate $PLUGIN_ID   # then re-run this script

INSTRUCTIONS

if $RUN_AFTER; then
    echo "==> Starting $PLUGIN_ID (Ctrl-C to stop)..."
    exec python3 "$PYTHON_PLUGIN"
fi
