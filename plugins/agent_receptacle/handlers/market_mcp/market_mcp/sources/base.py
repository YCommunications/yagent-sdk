# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Source protocol for market_mcp.

Every backend (CoinGecko, Yahoo, ...) implements the same async
contract so the dispatcher doesn't care who serves a symbol. Bars are
canonicalised here — UTC ISO-8601 timestamps and `o/h/l/c/v` floats —
so callers never see source-specific shapes.

Output bars must carry {ts, o, h, l, c, v}. Sources that
don't natively provide volume (CoinGecko OHLC endpoint) approximate it
from the matching market_chart series.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Protocol


class SourceError(RuntimeError):
    """Raised by sources for fatal per-symbol failures (404, rate limit,
    network down). Caught by the dispatcher and surfaced as a per-symbol
    warning so one bad ticker doesn't fail the whole snapshot."""


@dataclass(frozen=True)
class Bar:
    ts: str   # ISO-8601 UTC, e.g. "2026-05-29T14:00:00Z"
    o: float
    h: float
    l: float
    c: float
    v: float


@dataclass(frozen=True)
class Snapshot:
    """One symbol's worth of bars."""
    symbol: str
    interval: str          # echo of the caller's interval, validated
    bars: list[Bar]


class Source(Protocol):
    """All sources are async; CoinGecko uses httpx natively, Yahoo wraps
    yfinance's blocking calls via asyncio.to_thread()."""

    name: str

    async def fetch(
        self,
        symbol: str,
        interval: str,
        lookback_hours: int,
        want_volume: bool = True,
    ) -> Snapshot:
        """`want_volume=False` lets close-only callers (e.g. forecast_mcp)
        skip any extra upstream round-trip a source would otherwise make
        purely to populate `v`. Sources that get volume for free (Yahoo)
        ignore the flag; CoinGecko skips its second market_chart call."""
        ...

    async def aclose(self) -> None:
        ...
