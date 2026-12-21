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

"""Smoke test for correlate_mcp."""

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


def _send(proc, msg):
    proc.stdin.write((json.dumps(msg) + "\n").encode()); proc.stdin.flush()


def _recv(proc, timeout=30.0):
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
    ap.add_argument("--symbol", default="BTC")
    ap.add_argument("--window", type=int, default=6)
    ap.add_argument("--top-k", type=int, default=3)
    ap.add_argument("--backend", default=None,
                    help="override SENTIMENT_BACKEND for this run")
    args = ap.parse_args()

    if not _SERVER.exists():
        print(f"missing server: {_SERVER}", file=sys.stderr); return 2
    env = dict(os.environ); env.setdefault("PYTHONUNBUFFERED", "1")
    if args.backend:
        env["SENTIMENT_BACKEND"] = args.backend
    print(f"spawning: {sys.executable} {_SERVER} (sentiment={env.get('SENTIMENT_BACKEND', 'lexicon')})")
    proc = subprocess.Popen(
        [sys.executable, str(_SERVER)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=sys.stderr, env=env,
    )

    try:
        _send(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize",
                     "params": {"protocolVersion": "2024-11-05", "capabilities": {},
                                "clientInfo": {"name": "smoke", "version": "0"}}})
        init = _recv(proc); assert init.get("id") == 1, init
        print("initialize OK:", init.get("result", {}).get("serverInfo"))
        _send(proc, {"jsonrpc": "2.0", "method": "notifications/initialized", "params": {}})

        _send(proc, {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})
        tl = _recv(proc)
        names = [t.get("name") for t in tl.get("result", {}).get("tools", [])]
        assert "explain" in names, f"missing explain tool, got {names}"
        print(f"tools/list OK: {names}")

        _send(proc, {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                     "params": {"name": "explain",
                                "arguments": {"symbol": args.symbol,
                                              "window_hours": args.window,
                                              "top_k": args.top_k}}})
        call = _recv(proc, timeout=120.0)
        result = call.get("result")
        if result is None:
            print("explain ERROR:", call, file=sys.stderr); return 1
        payload = json.loads(result["content"][0]["text"])
        if "error" in payload:
            print(f"explain returned error: {payload['error']}", file=sys.stderr); return 1
        print("explain OK:")
        print(f"  symbol/window:    {payload['symbol']} / {payload['window_hours']}h")
        print(f"  price_change_pct: {payload['price_change_pct']}")
        print(f"  model:            {payload['model']}")
        print(f"  warnings:         {payload.get('warnings', [])}")
        print(f"  input_stale_sec:  {payload.get('input_stale_seconds')}")
        for it in payload.get("items", []):
            es = it.get("event_study", {})
            print(f"  [{it['ts']}] {it['source']}  "
                  f"car={es.get('car_pct', 0):+.2f}% "
                  f"z={es.get('car_zscore', 0):+.2f} "
                  f"agree={es.get('sign_agree')} "
                  f"sent={it['sentiment']['polarity']}({it['sentiment']['score']}) "
                  f"score={it.get('score')}")
            print(f"    {it['headline'][:100]}")
            print(f"    rationale: {it.get('rationale', '<missing>')}")
        return 0
    finally:
        try: proc.stdin.close()
        except Exception: pass
        proc.terminate()
        try: proc.wait(timeout=5)
        except subprocess.TimeoutExpired: proc.kill()


if __name__ == "__main__":
    sys.exit(main())
