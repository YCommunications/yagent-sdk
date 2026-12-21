# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Adapter to pull OHLCV from market_mcp's source layer.

We import sibling-handler code via the launcher's sys.path manipulation
(see ../server.py). The shape we need is small enough that we could
copy it, but keeping a single source of truth means a bug fix in D1
propagates here for free — at the cost of a documented coupling.
"""

from __future__ import annotations

import datetime as dt

from market_mcp.dispatch import Dispatcher as MarketDispatcher  # type: ignore
from market_mcp.sources import SourceError  # type: ignore

from .backends import HistoryBar


def _iso_to_epoch(iso: str) -> int:
    # market_mcp emits "...Z" — fromisoformat handles that since 3.11.
    t = dt.datetime.fromisoformat(iso.replace("Z", "+00:00"))
    return int(t.replace(tzinfo=dt.timezone.utc).timestamp())


class HistoryFetcher:
    def __init__(self) -> None:
        self._d = MarketDispatcher()

    async def fetch(self, symbol: str, interval: str, lookback_hours: int) -> list[HistoryBar]:
        try:
            # Forecast only needs close prices — ask the source to skip the
            # extra volume round-trip (CoinGecko's market_chart call). This
            # halves CoinGecko spend on the forecast path, the dominant
            # source of the rate-limit pressure observed in the field.
            snap, _src = await self._d.fetch(symbol, interval, lookback_hours,
                                             want_volume=False)
        except SourceError as e:
            raise RuntimeError(f"history fetch for {symbol}: {e}") from e
        return [HistoryBar(ts_seconds=_iso_to_epoch(b.ts), close=float(b.c))
                for b in snap.bars]

    async def aclose(self) -> None:
        await self._d.aclose()
