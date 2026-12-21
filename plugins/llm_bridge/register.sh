#!/usr/bin/env bash
# Provision the y-llm-bridge plugin against a running yagentd.
#
# Lightweight sibling of ./scripts/install.sh — this script only:
#   1. Resolves the `yagent` CLI (auto-detected; YAGENT=/path overrides).
#   2. Calls `yagent plugin register y-llm-bridge` for a fresh token.
#   3. Writes the resulting {id, token} into the per-platform config dir
#      at 0600, seeded from dist/y-llm-bridge.example.json so the LLM
#      defaults (llm_server URL, per-skill knobs) are populated.
#   4. Prints follow-up commands. With --run, exec the binary immediately.
#
# Use this instead of scripts/install.sh when you just want a working
# config in $HOME and a hand-runnable binary — no launchd/systemd unit,
# no install of the binary into ~/.local/bin. For the full launchd /
# systemd-managed install, use scripts/install.sh.
#
# Prereqs:
#   * yagentd is running (installed by the SDK's install.py).
#   * y-llm-bridge has been built (./build.sh here).

set -euo pipefail

PLUGIN_ID="y-llm-bridge"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Locate the plugin binary. Two layouts are supported, matching the daemon's
# installer: a source tree that was built here (build/y-llm-bridge) and an SDK
# package that ships the prebuilt binary (bin/y-llm-bridge). A locally built binary
# wins so an edit-build-run loop does not silently keep running the shipped
# one. Override with Y_LLM_BRIDGE_BIN=/path/to/y-llm-bridge.
if [[ -n "${Y_LLM_BRIDGE_BIN:-}" ]]; then
    BIN="${Y_LLM_BRIDGE_BIN}"
elif [[ -x "$SCRIPT_DIR/build/y-llm-bridge" ]]; then
    BIN="$SCRIPT_DIR/build/y-llm-bridge"
elif [[ -x "$SCRIPT_DIR/../../bin/y-llm-bridge" ]]; then
    # SDK package: one bin/ at the package root holds every runtime binary.
    BIN="$SCRIPT_DIR/../../bin/y-llm-bridge"
else
    # Pre-consolidation SDK archives kept it beside the plugin source.
    BIN="$SCRIPT_DIR/bin/y-llm-bridge"
fi
EXAMPLE_CONFIG="$SCRIPT_DIR/dist/y-llm-bridge.example.json"
RUN_AFTER=false

usage() {
    cat <<USAGE
Usage: $(basename "$0") [--run] [--id <plugin_id>]
  --run        Provision AND start the plugin in the foreground.
  --id <id>    Use a custom plugin id (default: $PLUGIN_ID).
ENV
  YAGENT            Override path to the yagent CLI (default: auto-detect).
  Y_LLM_BRIDGE_BIN  Override path to the y-llm-bridge binary.
  YAGENT_SOCKET     Override the daemon CLI socket path.
USAGE
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --run)     RUN_AFTER=true; shift ;;
        --id)      PLUGIN_ID="$2"; shift 2 ;;
        -h|--help) usage ;;
        *) echo "unknown arg: $1" >&2; usage ;;
    esac
done

# Resolve yagent CLI (same pattern as agent_receptacle/register.sh).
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
    echo "error: y-llm-bridge binary not found at $BIN" >&2
    echo "       Looked in $SCRIPT_DIR/build/, $SCRIPT_DIR/../../bin/ and $SCRIPT_DIR/bin/." >&2
    echo "       Build first:" >&2
    echo "         cd $SCRIPT_DIR && ./build.sh" >&2
    exit 1
fi

if [[ ! -f "$EXAMPLE_CONFIG" ]]; then
    echo "error: example config not found at $EXAMPLE_CONFIG" >&2
    echo "       Cannot seed defaults without it." >&2
    exit 1
fi

# Config file location (mirrors install.sh / dist convention).
case "$(uname -s)" in
    Darwin) CONFIG_DIR="$HOME/Library/Application Support/com.ycomm.y-llm-bridge" ;;
    *)      CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/y-llm-bridge" ;;
esac
CONFIG_FILE="$CONFIG_DIR/config.json"

echo
echo "==> Registering plugin '$PLUGIN_ID' with the daemon..."
if ! REGISTER_OUT=$("$YAGENT" plugin register "$PLUGIN_ID" \
        --desc "y-llm-bridge (LLM-backed skills)" 2>&1); then
    echo "error: yagent plugin register failed:" >&2
    echo "$REGISTER_OUT" >&2
    exit 1
fi
echo "$REGISTER_OUT"

# Parse token (same awk recipe as y-template/agent_receptacle).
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

# Refuse to silently clobber an existing config — operators with a tuned
# llm_server / skill block deserve to opt in.
if [[ -f "$CONFIG_FILE" ]]; then
    echo "warning: $CONFIG_FILE already exists." >&2
    read -r -p "Overwrite with a fresh config seeded from the example? [y/N] " ans
    case "${ans}" in
        y|Y|yes|YES) ;;
        *)
            echo "Keeping existing config. Update it manually with:" >&2
            echo "    id    = $PLUGIN_ID" >&2
            echo "    token = $TOKEN" >&2
            exit 0
            ;;
    esac
fi

# Seed from the shipped example, then patch in id + token. We use python3
# for JSON-safe editing rather than sed so a token containing JSON-special
# bytes (slashes, plus signs, equals signs in base64) stays unmolested.
if ! command -v python3 >/dev/null 2>&1; then
    echo "error: python3 required for JSON-safe config seeding" >&2
    exit 1
fi
python3 - "$EXAMPLE_CONFIG" "$CONFIG_FILE" "$PLUGIN_ID" "$TOKEN" <<'PY'
import json, sys
src, dst, plugin_id, token = sys.argv[1:]
with open(src, "r") as f:
    cfg = json.load(f)
cfg["id"]    = plugin_id
cfg["token"] = token
with open(dst, "w") as f:
    json.dump(cfg, f, indent=2)
    f.write("\n")
PY
chmod 600 "$CONFIG_FILE"
echo "==> Wrote $CONFIG_FILE (0600)"

cat <<INSTRUCTIONS

==> Next steps

Start the plugin in another terminal (or re-run this script with --run):

    $BIN

The bridge will read $CONFIG_FILE on start. Adjust llm_server.base_url
and per-skill knobs there if the defaults don't match your setup.

From a paired peer, the bridge advertises:

    /chat        — LLM-backed chat
    /summarize   — URL or inline text summarisation
    /translate   — translation
    /code-review — code review
    /agent       — tool-using chat (web_search, web_fetch)
    /clear       — wipe per-session conversation state

Daemon-side admin:

    $YAGENT session list
    $YAGENT plugin show $PLUGIN_ID
    $YAGENT plugin token rotate $PLUGIN_ID   # then re-run this script

For a launchd / systemd-managed install instead, use:

    ./scripts/install.sh --enable-service

INSTRUCTIONS

if $RUN_AFTER; then
    echo "==> Starting $PLUGIN_ID (Ctrl-C to stop)..."
    exec "$BIN"
fi
