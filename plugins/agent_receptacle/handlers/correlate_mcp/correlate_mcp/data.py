# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Adapters that pull bars (from market_mcp) and news (from news_mcp).

Cross-handler imports are enabled by the launcher's sys.path injection
(see ../server.py).
"""

from __future__ import annotations

import datetime as dt

from market_mcp.dispatch import Dispatcher as MarketDispatcher  # type: ignore
from market_mcp.sources import SourceError  # type: ignore
from news_mcp.dispatch import feeds_for  # type: ignore
from news_mcp.feeds import RSSFetcher  # type: ignore
from news_mcp.aliases import keywords_for  # type: ignore

from .correlate import NewsItem, PriceBar


def _iso_to_dt(iso: str) -> dt.datetime:
    return dt.datetime.fromisoformat(iso.replace("Z", "+00:00"))


class DataFetcher:
    def __init__(self) -> None:
        self._market = MarketDispatcher()
        self._news = RSSFetcher()

    async def aclose(self) -> None:
        await self._market.aclose()
        await self._news.aclose()

    async def fetch_bars(
        self, symbol: str, window_hours: int, padding_hours: int
    ) -> list[PriceBar]:
        total = max(2, window_hours + padding_hours)
        # Use hourly for short windows, daily otherwise (matches forecast_mcp).
        interval = "1h" if total <= 24 * 7 else "1d"
        try:
            snap, _ = await self._market.fetch(symbol, interval, total)
        except SourceError as e:
            raise RuntimeError(f"bars for {symbol}: {e}") from e
        return [PriceBar(ts=_iso_to_dt(b.ts), close=float(b.c)) for b in snap.bars]

    async def fetch_news(
        self, symbol: str, since_hours: int
    ) -> list[NewsItem]:
        urls = feeds_for([symbol])
        results = await self._news.fetch_many(urls)
        cutoff = dt.datetime.now(dt.timezone.utc) - dt.timedelta(hours=since_hours)
        kw = keywords_for(symbol)
        all_items: list[NewsItem] = []
        for url, val in results.items():
            if isinstance(val, Exception):
                continue
            for fi in val:
                if fi.ts < cutoff:
                    continue
                hay = (fi.title + "\n" + fi.summary).lower()
                if not any(k in hay for k in kw):
                    continue
                all_items.append(NewsItem(
                    ts=fi.ts, headline=fi.title, summary=fi.summary,
                    source=fi.source, url=fi.link,
                ))
        # Dedupe by URL.
        seen: set[str] = set()
        uniq: list[NewsItem] = []
        for it in all_items:
            key = it.url or it.headline
            if key in seen:
                continue
            seen.add(key)
            uniq.append(it)
        return uniq
