# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""FastMCP server: watch_eval_mcp.

Exposes one tool, `evaluate_watches`, called once per receptacle tick.

Request:
    {
        "watches": [
            {
                "watch_id": "01H...",
                "session_id": "sess-A",
                "notify_session_id": "sess-B",
                "peer_device_hash": "...",
                "symbol": "BTC",
                "kind": "price_breaks",
                "params": { ... },
                "last_value": { ... } | {},
                "created_at_unix": 1234567890,
                "last_check_unix": 0,
                "last_fire_unix": 0
            },
            ...
        ],
        "now_unix": 1234567890,
        "eval_interval_secs": 30,
        "eval_interval_bars": "1h",
        "eval_lookback_hours": 24
    }

Response (returned as the FastMCP text content block):
    {
        "results": [
            {
                "watch_id": "01H...",
                "fired": true | false,
                "next_last_value": { ... },           # always present
                "payload": { protocol, capability, content_type, payload },
                "error": "..."                         # optional
            },
            ...
        ]
    }

The receptacle stores `payload` JSON as-is and forwards it as the wire
body to the notify session. The binary does not interpret `kind` or
inspect `params` — that's entirely this module's responsibility.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import sys
from collections import defaultdict
from typing import Any

from mcp.server.fastmcp import FastMCP

from .conditions import (
    EvalResult,
    evaluate_news_event,
    evaluate_price_kind,
)
from .data import DataFetcher

# Module-level singleton, lazily constructed on first non-offline tick.
# Rebuilt-per-tick (the original behaviour) threw away CoinGecko's
# stale-fallback stash and HTTP connection pool every 30-60 s, which
# was the dominant contributor to user-visible 429 errors.
_FETCHER: DataFetcher | None = None
_FETCHER_LOCK = asyncio.Lock()


async def _get_fetcher() -> DataFetcher:
    global _FETCHER
    if _FETCHER is not None:
        return _FETCHER
    async with _FETCHER_LOCK:
        if _FETCHER is None:
            _FETCHER = DataFetcher()
        return _FETCHER


def _setup_logging() -> None:
    level = os.environ.get("WATCH_EVAL_MCP_LOG_LEVEL", "INFO").upper()
    logging.basicConfig(
        level=level,
        format="%(asctime)s %(levelname)s watch_eval_mcp: %(message)s",
        stream=sys.stderr,
    )


# Kinds that need OHLCV closes via market_mcp.
_PRICE_KINDS = {"price_breaks", "price_delta", "volatility_spike"}


def _result_dict(watch_id: str, r: EvalResult) -> dict[str, Any]:
    out: dict[str, Any] = {
        "watch_id":        watch_id,
        "fired":           r.fired,
        "next_last_value": r.next_last_value or {},
    }
    if r.payload is not None:
        out["payload"] = r.payload
    if r.error is not None:
        out["error"] = r.error
    return out


async def _evaluate_batch(
    watches: list[dict],
    now_unix: int,
    eval_interval_secs: int,
    eval_interval_bars: str,
    eval_lookback_hours: int,
) -> list[dict]:
    """Drive one evaluation pass over `watches`.

    Price-kind watches sharing (symbol, interval, lookback) make a single
    upstream market call. News-kind watches sharing a symbol share one
    feed sweep. Everything else is per-watch."""

    offline = os.environ.get("WATCH_EVAL_MCP_OFFLINE", "0").lower() in ("1", "true", "yes")
    # Reuse the process-wide singleton (see _FETCHER above). Per-tick
    # dedup state is cleared by reset_tick_caches(); the underlying
    # CoinGeckoSource HTTP pool and stale-fallback stash survive.
    fetcher: DataFetcher | None = None if offline else await _get_fetcher()
    if fetcher is not None:
        fetcher.reset_tick_caches()

    # First pass: precompute the data each watch needs.
    price_targets: dict[tuple[str, str, int], list[int]] = defaultdict(list)
    news_targets: dict[str, list[int]] = defaultdict(list)
    for idx, w in enumerate(watches):
        kind = w.get("kind", "")
        symbol = w.get("symbol", "")
        if kind in _PRICE_KINDS and symbol:
            price_targets[(symbol, eval_interval_bars, eval_lookback_hours)].append(idx)
        elif kind == "news_event" and symbol:
            news_targets[symbol].append(idx)

    closes_by_watch: dict[int, list[float]] = {}
    news_by_watch: dict[int, list] = {}
    fetch_errors: dict[int, str] = {}

    if fetcher is not None:
        for (symbol, interval, lookback), idxs in price_targets.items():
            try:
                closes = await fetcher.fetch_closes(symbol, interval, lookback)
            except Exception as e:
                for i in idxs:
                    fetch_errors[i] = f"market fetch failed: {e}"
                continue
            for i in idxs:
                closes_by_watch[i] = closes

        for symbol, idxs in news_targets.items():
            try:
                items = await fetcher.fetch_news(symbol, eval_lookback_hours)
            except Exception as e:
                for i in idxs:
                    fetch_errors[i] = f"news fetch failed: {e}"
                continue
            for i in idxs:
                news_by_watch[i] = items
    else:
        # Offline mode: every fetch becomes an error so the receptacle
        # surfaces it once. Used in unit tests and dry-run modes.
        for idxs in price_targets.values():
            for i in idxs:
                fetch_errors[i] = "offline mode (WATCH_EVAL_MCP_OFFLINE=1)"
        for idxs in news_targets.values():
            for i in idxs:
                fetch_errors[i] = "offline mode (WATCH_EVAL_MCP_OFFLINE=1)"

    # NOTE: do NOT aclose() the fetcher here — it's a process-wide
    # singleton. Closing would tear down the HTTP pool we want to reuse
    # on the next tick. The singleton is released on server shutdown via
    # the FastMCP lifecycle (process exit drops the httpx clients).

    # Second pass: evaluate.
    results: list[dict] = []
    for idx, w in enumerate(watches):
        wid = w.get("watch_id", "")
        kind = w.get("kind", "")
        if idx in fetch_errors:
            results.append(_result_dict(wid, EvalResult(error=fetch_errors[idx])))
            continue
        try:
            if kind in _PRICE_KINDS:
                closes = closes_by_watch.get(idx, [])
                r = evaluate_price_kind(
                    w, closes=closes, now_unix=now_unix,
                    eval_interval_secs=eval_interval_secs)
            elif kind == "news_event":
                items = news_by_watch.get(idx, [])
                r = evaluate_news_event(
                    w, items=items, now_unix=now_unix,
                    eval_interval_secs=eval_interval_secs)
            else:
                r = EvalResult(error=f"unsupported kind '{kind}'")
        except Exception as e:                                # noqa: BLE001
            r = EvalResult(error=f"evaluator crashed: {e}")
        results.append(_result_dict(wid, r))

    return results


def build_server() -> FastMCP:
    _setup_logging()
    mcp = FastMCP("watch_eval_mcp")

    @mcp.tool()
    async def evaluate_watches(
        watches: list[dict],
        now_unix: int,
        eval_interval_secs: int = 30,
        eval_interval_bars: str = "1h",
        eval_lookback_hours: int = 24,
    ) -> dict:
        """Evaluate a batch of watches; return {results: [...]}.

        The receptacle's C++ alert subsystem calls this once per tick
        with every active watch in the SQLite store. Each returned
        result tells the receptacle whether to insert + ship an alert
        and what state to persist for next tick.
        """
        results = await _evaluate_batch(
            watches=watches or [],
            now_unix=int(now_unix),
            eval_interval_secs=int(eval_interval_secs),
            eval_interval_bars=str(eval_interval_bars),
            eval_lookback_hours=int(eval_lookback_hours),
        )
        return {"results": results}

    return mcp


def main() -> None:
    build_server().run()


if __name__ == "__main__":
    main()
