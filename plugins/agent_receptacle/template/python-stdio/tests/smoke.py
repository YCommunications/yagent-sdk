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

"""Offline smoke test for the {{NAME}} handler.

Launches server.py via the local .venv (if present) or system python3,
performs the MCP initialize + tools/list handshake on stdio, and verifies
that 'echo' is exposed and round-trips. Exits 0 on success, nonzero on
any failure.

Run before installing into handlers.d/ — this catches the most common
template-edit mistakes (mis-typed tool name, missing import, syntax
errors) without spawning the receptacle.
"""
from __future__ import annotations

import json
import os
import selectors
import subprocess
import sys
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
HANDLER_DIR = HERE.parent


def resolve_python() -> str:
    venv = HANDLER_DIR / ".venv" / "bin" / "python3"
    if venv.exists():
        return str(venv)
    import shutil
    found = shutil.which("python3")
    if not found:
        print("error: no python3 in PATH and no .venv set up", file=sys.stderr)
        sys.exit(2)
    return found


def main() -> int:
    py = resolve_python()
    proc = subprocess.Popen(
        [py, str(HANDLER_DIR / "server.py")],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    )
    assert proc.stdin is not None and proc.stdout is not None

    def send(obj: dict) -> None:
        proc.stdin.write((json.dumps(obj) + "\n").encode())
        proc.stdin.flush()

    def recv(timeout: float = 10.0) -> dict | None:
        sel = selectors.DefaultSelector()
        sel.register(proc.stdout, selectors.EVENT_READ)
        deadline = time.monotonic() + timeout
        buf = b""
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not sel.select(remaining):
                return None
            chunk = proc.stdout.readline()
            if not chunk:
                return None
            buf += chunk
            if buf.endswith(b"\n"):
                return json.loads(buf.decode())

    try:
        send({
            "jsonrpc": "2.0", "id": 1, "method": "initialize",
            "params": {
                "protocolVersion": "2025-06-18",
                "capabilities": {},
                "clientInfo": {"name": "smoke", "version": "0"},
            },
        })
        init = recv()
        if init is None:
            print("FAIL: initialize timed out", file=sys.stderr)
            return 1
        print(f"ok: initialize -> {init.get('result', {}).get('serverInfo', {})}")

        send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        send({"jsonrpc": "2.0", "id": 2, "method": "tools/list"})
        tl = recv()
        if tl is None:
            print("FAIL: tools/list timed out", file=sys.stderr)
            return 1
        tools = tl.get("result", {}).get("tools", [])
        names = [t.get("name") for t in tools]
        print(f"ok: tools/list -> {names}")
        if "echo" not in names:
            print(f"FAIL: 'echo' tool not advertised", file=sys.stderr)
            return 1

        send({
            "jsonrpc": "2.0", "id": 3, "method": "tools/call",
            "params": {"name": "echo", "arguments": {"text": "hello"}},
        })
        call = recv()
        if call is None:
            print("FAIL: tools/call timed out", file=sys.stderr)
            return 1
        content = call.get("result", {}).get("content", [])
        if not content or content[0].get("text") != "hello":
            print(f"FAIL: echo did not round-trip: {call}", file=sys.stderr)
            return 1
        print("ok: echo round-tripped")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
