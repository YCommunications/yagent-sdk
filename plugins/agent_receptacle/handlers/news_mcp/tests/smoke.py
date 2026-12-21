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

"""Smoke test for news_mcp. Round-trips initialize / tools/list / fetch."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path

_HERE = Path(__file__).resolve().parent
_SERVER = _HERE.parent / "server.py"


def _send(proc: subprocess.Popen, msg: dict) -> None:
    line = json.dumps(msg) + "\n"
    assert proc.stdin is not None
    proc.stdin.write(line.encode()); proc.stdin.flush()


def _recv(proc: subprocess.Popen, timeout: float = 30.0) -> dict:
    assert proc.stdout is not None
    deadline = time.monotonic() + timeout
    buf = b""
    while True:
        if time.monotonic() > deadline:
            raise TimeoutError("no JSON-RPC line within deadline")
        chunk = proc.stdout.readline()
        if not chunk:
            time.sleep(0.05); continue
        buf += chunk
        try:
            return json.loads(buf.decode())
        except json.JSONDecodeError:
            continue


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbols", default="BTC,AAPL")
    ap.add_argument("--since", type=int, default=24)
    ap.add_argument("--max", type=int, default=5)
    args = ap.parse_args()

    if not _SERVER.exists():
        print(f"missing server: {_SERVER}", file=sys.stderr); return 2

    env = dict(os.environ); env.setdefault("PYTHONUNBUFFERED", "1")
    print(f"spawning: {sys.executable} {_SERVER}")
    proc = subprocess.Popen(
        [sys.executable, str(_SERVER)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=sys.stderr, env=env,
    )

    try:
        _send(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize",
                     "params": {"protocolVersion": "2024-11-05",
                                "capabilities": {},
                                "clientInfo": {"name": "smoke", "version": "0"}}})
        init = _recv(proc); assert init.get("id") == 1, init
        print("initialize OK:", init.get("result", {}).get("serverInfo"))
        _send(proc, {"jsonrpc": "2.0", "method": "notifications/initialized", "params": {}})

        _send(proc, {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})
        tl = _recv(proc)
        names = [t.get("name") for t in tl.get("result", {}).get("tools", [])]
        assert "fetch" in names, f"missing fetch tool, got {names}"
        print(f"tools/list OK: {names}")

        _send(proc, {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                     "params": {"name": "fetch",
                                "arguments": {"symbols": [s.strip() for s in args.symbols.split(",") if s.strip()],
                                              "since_hours": args.since,
                                              "max_items":   args.max}}})
        call = _recv(proc, timeout=60.0)
        result = call.get("result")
        if result is None:
            print("fetch ERROR:", call, file=sys.stderr); return 1
        payload = json.loads(result["content"][0]["text"])
        items = payload.get("items", [])
        print(f"fetch OK: {len(items)} items, warnings={len(payload.get('warnings', []))}")
        for it in items[:5]:
            print(f"  [{it['symbol']}] {it['ts']}  {it['source']}  {it['headline'][:80]}")
        for w in payload.get("warnings", [])[:5]:
            print(f"  warn: {w}")
        return 0
    finally:
        try:
            assert proc.stdin is not None; proc.stdin.close()
        except Exception:
            pass
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
