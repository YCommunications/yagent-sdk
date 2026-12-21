# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Data plumbing — wraps market_mcp + news_mcp.

Resolved per process; reused across evaluation ticks. Closes cache is
trivial (per-symbol-per-interval) so a batch of price watches for the
same symbol shares one upstream fetch.
"""

from __future__ import annotations

import asyncio
import datetime as dt
from typing import Optional

from market_mcp.dispatch import Dispatcher as MarketDispatcher  # type: ignore
from market_mcp.sources import SourceError  # type: ignore
from news_mcp.dispatch import feeds_for  # type: ignore
from news_mcp.feeds import RSSFetcher  # type: ignore
from news_mcp.aliases import keywords_for  # type: ignore

from .conditions import NewsItem


class DataFetcher:
    """Wraps market_mcp and news_mcp.

    Lifetime: ONE instance per watch_eval_mcp process, reused across every
    evaluation tick. The underlying CoinGeckoSource carries `_last_good`
    (stale-fallback stash) and a pooled httpx client; both are wasted if
    we rebuild this on every tick (as the original code did) — every tick
    re-paid the cold-cache cost AND the cold-pool TCP handshake against
    api.coingecko.com, and any momentary 429 was immediately re-tried
    against a freshly-empty stale stash. Persistent reuse is the dominant
    rate-limit-pressure reduction.

    The per-tick dedup caches (`_close_cache`, `_news_cache`) ARE cleared
    between ticks — they exist to dedup multiple watches in the same
    batch that share a symbol, not to serve stale data across ticks.
    """

    def __init__(self) -> None:
        self._market = MarketDispatcher()
        self._news = RSSFetcher()
        self._close_cache: dict[tuple[str, str, int], list[float]] = {}
        self._news_cache: dict[str, list[NewsItem]] = {}

    def reset_tick_caches(self) -> None:
        """Drop the in-tick dedup caches. Underlying source state
        (HTTP clients, `_last_good`, RSSFetcher's TTL cache) is preserved.
        Call at the start of each evaluate_watches invocation."""
        self._close_cache.clear()
        self._news_cache.clear()

    async def aclose(self) -> None:
        await self._market.aclose()
        await self._news.aclose()

    async def fetch_closes(self, symbol: str, interval: str,
                           lookback_hours: int) -> list[float]:
        key = (symbol.upper(), interval, lookback_hours)
        if key in self._close_cache:
            return self._close_cache[key]
        try:
            snap, _src = await self._market.fetch(symbol, interval,
                                                  lookback_hours,
                                                  want_volume=False)
        except SourceError as e:
            raise RuntimeError(f"bars for {symbol}: {e}") from e
        closes = [float(b.c) for b in snap.bars]
        self._close_cache[key] = closes
        return closes

    async def fetch_news(self, symbol: str, since_hours: int) -> list[NewsItem]:
        if symbol in self._news_cache:
            return self._news_cache[symbol]
        urls = feeds_for([symbol])
        results = await self._news.fetch_many(urls)
        cutoff = dt.datetime.now(dt.timezone.utc) - dt.timedelta(hours=since_hours)
        kw = [k.lower() for k in keywords_for(symbol)]
        all_items: list[NewsItem] = []
        for url, val in results.items():
            if isinstance(val, Exception):
                continue
            for fi in val:
                if fi.ts < cutoff:
                    continue
                hay = (fi.title + "\n" + fi.summary).lower()
                if kw and not any(k in hay for k in kw):
                    continue
                all_items.append(NewsItem(
                    ts=fi.ts, headline=fi.title, summary=fi.summary,
                    source=fi.source, url=fi.link,
                ))
        # Dedupe by URL/headline, then sort newest-first so conditions
        # can iterate items[0] forward.
        seen: set[str] = set()
        uniq: list[NewsItem] = []
        for it in all_items:
            key = it.url or it.headline
            if key in seen:
                continue
            seen.add(key)
            uniq.append(it)
        uniq.sort(key=lambda x: x.ts, reverse=True)
        self._news_cache[symbol] = uniq
        return uniq
