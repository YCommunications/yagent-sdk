# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""FastMCP server: market_mcp.

One tool — `snapshot` — over MCP stdio. The receptacle's mcp.call
handler spawns this as a child process and forwards JSON-RPC verbatim.

Tool shape:

    snapshot(symbols: list[str], interval: str, lookback_hours: int)
        -> { series, as_of, stale_seconds, sources, warnings }

We return a plain dict; FastMCP serialises it into a single text content
block. The Analyst plugin parses that JSON to populate the LLM context.
"""

from __future__ import annotations

import asyncio
import datetime as dt
import logging
import os
import re
from typing import Any

from mcp.server.fastmcp import FastMCP

from .cache import CacheKey, TTLCache
from .dispatch import Dispatcher
from .sources import SourceError, Snapshot

# Caps
_MAX_SYMBOLS = 16
_MIN_LOOKBACK = 1
_MAX_LOOKBACK = 720  # 30d, matches forecast horizon
_VALID_INTERVALS = ("1m", "5m", "15m", "1h", "1d")


def _now_utc_iso() -> str:
    return (
        dt.datetime.now(dt.timezone.utc)
        .replace(microsecond=0)
        .isoformat()
        .replace("+00:00", "Z")
    )


def _setup_logging() -> None:
    level = os.environ.get("MARKET_MCP_LOG_LEVEL", "INFO").upper()
    # Stderr ONLY — stdout is the MCP transport. A stray print() here
    # corrupts the JSON-RPC stream and the receptacle will reject every
    # subsequent message as BadResponse.
    logging.basicConfig(
        level=level,
        format="%(asctime)s %(levelname)s market_mcp: %(message)s",
        stream=__import__("sys").stderr,
    )


# `[source:]TICKER`: news_mcp's ticker rule (Audit C9) with an optional source
# prefix. Anything else (`?`, `/`, `#`, spaces) would reshape the upstream
# request URL, and the symbol is also a cache and database key.
_SYMBOL_RE = re.compile(r"(?:[A-Za-z]{1,16}:\s*)?[A-Za-z0-9.\-^=]{1,16}")


def _validate(symbols: list[str], interval: str, lookback_hours: int) -> None:
    if not isinstance(symbols, list) or not symbols:
        raise ValueError("symbols must be a non-empty array")
    if len(symbols) > _MAX_SYMBOLS:
        raise ValueError(f"symbols may contain at most {_MAX_SYMBOLS} items")
    for s in symbols:
        if not isinstance(s, str) or not s.strip():
            raise ValueError("every symbol must be a non-empty string")
        if not _SYMBOL_RE.fullmatch(s.strip()):
            raise ValueError(f"invalid symbol {s[:32]!r}: [source:]TICKER, letters, digits and .-^=")
    if interval not in _VALID_INTERVALS:
        raise ValueError(
            f"interval must be one of {list(_VALID_INTERVALS)}, got {interval!r}"
        )
    if not (_MIN_LOOKBACK <= lookback_hours <= _MAX_LOOKBACK):
        raise ValueError(
            f"lookback_hours must be in [{_MIN_LOOKBACK}, {_MAX_LOOKBACK}], "
            f"got {lookback_hours}"
        )


def _bucket_for(source: str, interval: str, lookback_hours: int) -> int:
    """Coarsen lookback so two near-identical requests share one cache slot."""
    if source == "coingecko":
        # CoinGecko's OHLC endpoint snaps to {1, 7, 30, ...} day buckets;
        # any lookback within the same bucket returns the same payload.
        if lookback_hours <= 24:
            return 1
        if lookback_hours <= 24 * 7:
            return 7
        if lookback_hours <= 24 * 30:
            return 30
        return 365
    # Yahoo: bucket by 6-hour granularity so jittered lookback windows
    # converge. Within a 60s TTL this almost always matches.
    return ((lookback_hours - 1) // 6 + 1) * 6


def build_server() -> FastMCP:
    _setup_logging()
    log = logging.getLogger("market_mcp")

    server = FastMCP(
        name="market_mcp",
        instructions=(
            "Returns recent OHLCV bars for crypto (BTC/ETH/...) via "
            "CoinGecko and equities (SPY/AAPL/...) via Yahoo Finance. "
            "Use this before any forecast or correlation call."
        ),
    )
    dispatcher = Dispatcher()

    ttl_sec = float(os.environ.get("MARKET_MCP_CACHE_TTL_SEC", "60"))
    cache: TTLCache[Snapshot] = TTLCache(ttl_seconds=ttl_sec)

    @server.tool(
        name="snapshot",
        description=(
            "Fetch real-time and historical OHLCV (open/high/low/close/volume) "
            "for one or more market symbols. Crypto tickers route to CoinGecko; "
            "everything else to Yahoo Finance. Cache TTL is 60s per (symbol, "
            "interval, lookback bucket). Prefix a symbol with 'coingecko:' or "
            "'yahoo:' to force a source."
        ),
    )
    async def snapshot(
        symbols: list[str],
        interval: str = "1h",
        lookback_hours: int = 168,
    ) -> dict[str, Any]:
        _validate(symbols, interval, lookback_hours)

        async def one(raw: str) -> tuple[str, Snapshot | None, str | None, str, float]:
            """-> (raw_input, snapshot, warning, source_used, stale_seconds)"""
            try:
                from .dispatch import parse_symbol
                routed = parse_symbol(raw)
                key = CacheKey(
                    source=routed.source_name,
                    symbol=routed.symbol,
                    interval=interval,
                    lookback_bucket=_bucket_for(
                        routed.source_name, interval, lookback_hours
                    ),
                )

                async def fetch_one() -> Snapshot:
                    snap, _src = await dispatcher.fetch(raw, interval, lookback_hours)
                    return snap

                snap, age = await cache.get_or_fetch(key, fetch_one)
                return raw, snap, None, routed.source_name, age
            except SourceError as e:
                log.warning("snapshot %s failed: %s", raw, e)
                return raw, None, f"{raw}: {e}", "unknown", 0.0
            except Exception as e:  # pragma: no cover — last-resort guard
                log.exception("snapshot %s crashed", raw)
                return raw, None, f"{raw}: internal error: {e}", "unknown", 0.0

        # Parallelise across symbols — they hit independent upstreams.
        results = await asyncio.gather(*[one(s) for s in symbols])

        series: dict[str, list[dict[str, Any]]] = {}
        sources: dict[str, str] = {}
        warnings: list[str] = []
        max_age = 0.0
        for raw, snap, warn, src, age in results:
            if warn:
                warnings.append(warn)
                continue
            assert snap is not None
            series[snap.symbol] = [
                {"ts": b.ts, "o": b.o, "h": b.h, "l": b.l, "c": b.c, "v": b.v}
                for b in snap.bars
            ]
            sources[snap.symbol] = src
            if age > max_age:
                max_age = age

        return {
            "series": series,
            "as_of": _now_utc_iso(),
            "stale_seconds": int(max_age),
            "sources": sources,
            "warnings": warnings,
        }

    # FastMCP stops the server on receiving EOF on stdin (parent died);
    # we don't need an explicit shutdown hook. Dispatcher.aclose() leaks
    # at exit, which is harmless — the process is going away.

    return server


def main() -> None:
    server = build_server()
    server.run()


if __name__ == "__main__":
    main()
