#!/usr/bin/env bash
# Provision the y-template plugin against a running yagentd.
#
# What this does
# --------------
#   1. Looks up the `yagent` CLI (auto-detected if you ran cmake --build
#      from agent/; otherwise pass YAGENT=/path/to/yagent).
#   2. Calls `yagent plugin register y-template` to mint a fresh token.
#   3. Writes <token, plugin_id> into the plugin's local config file:
#        macOS — ~/Library/Application Support/com.ycomm.y-template/config.json
#        Linux — ${XDG_CONFIG_HOME:-~/.config}/y-template/config.json
#      (The C++ binary ignores this file — it only reads --token from argv —
#      but the file is the convention for register helpers and is what a
#      production-ready fork should load from on startup.)
#   4. Prints the exact command to start the plugin.
#   5. With --run, immediately execs the y-template binary with the token
#      (build/y-template if you built here, otherwise the packaged bin/).
#
# Prerequisites
# -------------
#   * yagentd is running (see ../../agent/ for build + install).
#   * y-template has been built (cmake --build build -j here).

set -euo pipefail

PLUGIN_ID="y-template"
PLUGIN_SKILL="skeleton"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Locate the plugin binary. Two layouts are supported, matching the daemon's
# installer: a source tree that was built here (build/y-template) and an SDK
# package that ships the prebuilt binary (bin/y-template). A locally built binary
# wins so an edit-build-run loop does not silently keep running the shipped
# one. Override with Y_TEMPLATE_BIN=/path/to/y-template.
if [[ -n "${Y_TEMPLATE_BIN:-}" ]]; then
    BIN="${Y_TEMPLATE_BIN}"
elif [[ -x "$SCRIPT_DIR/build/y-template" ]]; then
    BIN="$SCRIPT_DIR/build/y-template"
elif [[ -x "$SCRIPT_DIR/../../bin/y-template" ]]; then
    # SDK package: one bin/ at the package root holds every runtime binary.
    BIN="$SCRIPT_DIR/../../bin/y-template"
else
    # Pre-consolidation SDK archives kept it beside the plugin source.
    BIN="$SCRIPT_DIR/bin/y-template"
fi
RUN_AFTER=false

usage() {
    cat <<USAGE
Usage: $(basename "$0") [--run] [--id <plugin_id>]
  --run        Provision AND start the plugin in the foreground.
  --id <id>    Use a custom plugin id (default: $PLUGIN_ID).
ENV
  YAGENT          Override path to the yagent CLI (default: auto-detect).
  Y_TEMPLATE_BIN  Override path to the y-template binary.
  YAGENT_SOCKET   Override the daemon CLI socket path.
USAGE
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --run)     RUN_AFTER=true; shift ;;
        --id)      [[ $# -ge 2 ]] || usage; PLUGIN_ID="$2"; shift 2 ;;
        -h|--help) usage ;;
        *) echo "unknown arg: $1" >&2; usage ;;
    esac
done

# Resolve the yagent CLI.
if [[ -z "${YAGENT:-}" ]]; then
    if command -v yagent >/dev/null 2>&1; then
        YAGENT="$(command -v yagent)"
    elif [[ -x "$SCRIPT_DIR/../../agent/build/yagent" ]]; then
        YAGENT="$SCRIPT_DIR/../../agent/build/yagent"
    elif [[ -x "$SCRIPT_DIR/../../bin/yagent" ]]; then
        # Layout inside a release archive (dist/<plat>/bin + plugins/template).
        YAGENT="$SCRIPT_DIR/../../bin/yagent"
    else
        echo "error: yagent CLI not found." >&2
        echo "       Set YAGENT=/path/to/yagent or build agent first." >&2
        exit 1
    fi
fi
echo "using yagent: $YAGENT"

if [[ ! -x "$BIN" ]]; then
    echo "error: y-template binary not found at $BIN" >&2
    echo "       Looked in $SCRIPT_DIR/build/, $SCRIPT_DIR/../../bin/ and $SCRIPT_DIR/bin/." >&2
    echo "       Build first:" >&2
    echo "         cd $SCRIPT_DIR && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j" >&2
    exit 1
fi

# Config file location (mirrors the y-echo convention).
case "$(uname -s)" in
    Darwin) CONFIG_DIR="$HOME/Library/Application Support/com.ycomm.y-template" ;;
    *)      CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/y-template" ;;
esac
CONFIG_FILE="$CONFIG_DIR/config.json"

echo
echo "==> Registering plugin '$PLUGIN_ID' with the daemon..."
if ! REGISTER_OUT=$("$YAGENT" plugin register "$PLUGIN_ID" --desc "y-template skeleton plugin" 2>&1); then
    echo "error: yagent plugin register failed:" >&2
    echo "$REGISTER_OUT" >&2
    exit 1
fi
echo "$REGISTER_OUT"

# Parse the token out of the CLI's output. Same awk as y-echo's register.sh —
# the format is a "Token" header followed by the token on its own line.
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

cat <<INSTRUCTIONS

==> Next steps

Start the plugin in another terminal (or re-run this script with --run):

    $BIN --id $PLUGIN_ID --token $TOKEN

Then, from the paired peer, type:

    /skills                 — see /$PLUGIN_SKILL listed
    /$PLUGIN_SKILL hello    — the plugin replies "hello"

Daemon-side admin:

    $YAGENT session list
    $YAGENT session bind <session-id> $PLUGIN_ID --skill $PLUGIN_SKILL
    $YAGENT plugin show $PLUGIN_ID
    $YAGENT plugin token rotate $PLUGIN_ID   # then re-run this script

INSTRUCTIONS

if $RUN_AFTER; then
    echo "==> Starting $PLUGIN_ID (Ctrl-C to stop)..."
    exec "$BIN" --id "$PLUGIN_ID" --token "$TOKEN"
fi
