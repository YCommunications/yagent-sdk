#!/usr/bin/env bash
# A cron job that reports to the phone through a long-running agent with no
# child process:
#
#   yagent run --name ops --sessions <session-id> --no-child &   # once, e.g. at login
#   0 2 * * * /path/to/nightly.sh                                  # crontab
#
# `--agent ops` finds that wrapper's socket; nothing here needs a token.
set -euo pipefail

# cron starts with a minimal environment: find yagent where the SDK installer
# puts it, and on Linux the runtime directory that holds the agent's socket.
export PATH="${HOME}/.local/bin:/usr/local/bin:${PATH}"
if [[ "$(uname -s)" == "Linux" && -z "${XDG_RUNTIME_DIR:-}" ]]; then
    export XDG_RUNTIME_DIR="/run/user/$(id -u)"
fi

failures=0
# ... run the nightly suite here and count failures ...

if [[ ${failures} -gt 0 ]]; then
    yagent notify "Nightly run finished: ${failures} failure(s)" --agent ops --priority high
    # Ask before doing something about it. Exit 0 = answered (read "selected").
    if answer=$(yagent ask "Re-run the failed tests now?" --agent ops --timeout 600 \
                  --option rerun=Re-run --option skip=Leave it); then
        if [[ "${answer}" == *'"selected":["rerun"]'* ]]; then
            echo "re-running failed tests"
        fi
    fi
else
    yagent notify "Nightly run finished: all green" --agent ops --priority low
fi
