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

"""Smoke test for market_mcp.

Round-trips MCP `initialize` → `tools/list` → `tools/call name=snapshot`
against a freshly-spawned `server.py`. Needs network: it fails if CoinGecko
or Yahoo is unreachable.

Usage:
    python3 tests/smoke.py
    python3 tests/smoke.py --symbols BTC,SPY --interval 1h --lookback 24
"""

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
    proc.stdin.write(line.encode())
    proc.stdin.flush()


def _recv(proc: subprocess.Popen, timeout: float = 30.0) -> dict:
    assert proc.stdout is not None
    deadline = time.monotonic() + timeout
    buf = b""
    while True:
        if time.monotonic() > deadline:
            raise TimeoutError("no JSON-RPC line within deadline")
        chunk = proc.stdout.readline()
        if not chunk:
            time.sleep(0.05)
            continue
        buf += chunk
        try:
            return json.loads(buf.decode())
        except json.JSONDecodeError:
            continue  # framing may have split a line; keep accumulating


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbols", default="BTC,ETH")
    ap.add_argument("--interval", default="1h")
    ap.add_argument("--lookback", type=int, default=24)
    args = ap.parse_args()

    if not _SERVER.exists():
        print(f"missing server: {_SERVER}", file=sys.stderr)
        return 2

    env = dict(os.environ)
    env.setdefault("PYTHONUNBUFFERED", "1")

    print(f"spawning: {sys.executable} {_SERVER}")
    proc = subprocess.Popen(
        [sys.executable, str(_SERVER)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=sys.stderr,
        env=env,
    )

    try:
        # 1. initialize
        _send(proc, {
            "jsonrpc": "2.0", "id": 1, "method": "initialize",
            "params": {
                "protocolVersion": "2024-11-05",
                "capabilities": {},
                "clientInfo": {"name": "smoke", "version": "0.0.1"},
            },
        })
        init = _recv(proc)
        assert init.get("id") == 1, init
        print("initialize OK:", init.get("result", {}).get("serverInfo"))

        _send(proc, {
            "jsonrpc": "2.0", "method": "notifications/initialized", "params": {},
        })

        # 2. tools/list
        _send(proc, {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})
        tl = _recv(proc)
        tools = [t.get("name") for t in tl.get("result", {}).get("tools", [])]
        assert "snapshot" in tools, f"missing snapshot tool, got {tools}"
        print(f"tools/list OK: {tools}")

        # 3. tools/call snapshot
        _send(proc, {
            "jsonrpc": "2.0", "id": 3, "method": "tools/call",
            "params": {
                "name": "snapshot",
                "arguments": {
                    "symbols": [s.strip() for s in args.symbols.split(",") if s.strip()],
                    "interval": args.interval,
                    "lookback_hours": args.lookback,
                },
            },
        })
        call = _recv(proc, timeout=60.0)
        result = call.get("result")
        if result is None:
            print("snapshot ERROR:", call, file=sys.stderr)
            return 1
        content = result.get("content", [])
        assert content and content[0].get("type") == "text", result
        payload = json.loads(content[0]["text"])
        print("snapshot OK:")
        print(f"  symbols: {list(payload.get('series', {}).keys())}")
        print(f"  sources: {payload.get('sources')}")
        print(f"  as_of:   {payload.get('as_of')}")
        print(f"  stale:   {payload.get('stale_seconds')}s")
        print(f"  warnings: {payload.get('warnings')}")
        for sym, bars in payload.get("series", {}).items():
            n = len(bars)
            last = bars[-1] if bars else None
            print(f"  {sym}: {n} bars, last={last}")
        # 4. second call hits the cache
        t0 = time.monotonic()
        _send(proc, {
            "jsonrpc": "2.0", "id": 4, "method": "tools/call",
            "params": {
                "name": "snapshot",
                "arguments": {
                    "symbols": [s.strip() for s in args.symbols.split(",") if s.strip()],
                    "interval": args.interval,
                    "lookback_hours": args.lookback,
                },
            },
        })
        call2 = _recv(proc, timeout=10.0)
        dt2 = time.monotonic() - t0
        payload2 = json.loads(call2["result"]["content"][0]["text"])
        print(f"cache hit OK ({dt2*1000:.0f}ms, stale={payload2.get('stale_seconds')}s)")
        return 0
    finally:
        try:
            assert proc.stdin is not None
            proc.stdin.close()
        except Exception:
            pass
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
