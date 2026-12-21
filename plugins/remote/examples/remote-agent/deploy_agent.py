#!/usr/bin/env python3
# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""A custom agent that asks the phone before it acts — the "exact asks" level.

Run it under the wrapper so the phone sees its output and can answer:

    yagent run --name builder --sessions <session-id> --mode approve -- \\
        python3 deploy_agent.py

`yagent ask` blocks until someone answers on the phone (or the timeout), then
prints ONE JSON result on stdout. Exit 0 means "answered" — including Deny —
never "approved": always read `selected`. Nothing is approved by default.

Standard library only.
"""

import json
import subprocess
import sys
import time


def ask(question, options, fields=(), timeout=300):
    """Ask the phone; returns (exit_code, result dict).

    `fields` are typed values the phone fills in with the answer, as
    "KEY[:TYPE][=DEFAULT]" (see `yagent ask --help`); they come back typed in
    result["fields"]."""
    cmd = ["yagent", "ask", question, "--timeout", str(timeout)]
    for key, label in options:
        cmd += ["--option", f"{key}={label}"]
    for spec in fields:
        cmd += ["--field", spec]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, text=True)
    try:
        result = json.loads(proc.stdout.strip() or "{}")
    except ValueError:
        result = {"status": "unavailable", "error": proc.stdout.strip()}
    return proc.returncode, result


def notify(text, priority="normal"):
    subprocess.run(["yagent", "notify", text, "--priority", priority],
                   stdout=subprocess.DEVNULL)


def main():
    print("building release 1.4.2 ...", flush=True)
    for step in ("compile", "unit tests", "package"):
        time.sleep(1)
        print(f"  {step}: ok", flush=True)

    code, result = ask("Deploy 1.4.2 to staging?",
                       [("approve", "Deploy"), ("deny", "Don't deploy")],
                       fields=["replicas:integer=2"])
    if code == 2:
        print("no answer in time — not deploying", flush=True)
        return 1
    if code != 0:
        print(f"could not ask ({result.get('status')}): {result.get('error', '')}", flush=True)
        return 1
    if result.get("selected") != ["approve"]:
        print("deployment declined from the phone", flush=True)
        return 0

    replicas = result.get("fields", {}).get("replicas", 2)
    print(f"deploying to staging with {replicas} replica(s) ...", flush=True)
    time.sleep(2)
    print("staging is live", flush=True)
    notify("1.4.2 is live on staging", priority="high")
    return 0


if __name__ == "__main__":
    sys.exit(main())
