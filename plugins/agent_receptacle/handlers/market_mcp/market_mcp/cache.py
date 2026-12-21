# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""TTL cache for upstream snapshot fetches.

A 60 s TTL cache per (symbol, interval) spares upstream rate limits.
We key by (source, symbol, interval, lookback_bucket) so a
hardcoded list of crypto tickers doesn't accidentally bypass the cache
when a peer asks for "BTC" via two different sources.

Async-safe: a single asyncio.Lock per key dedupes concurrent fetches
(cache stampede protection), which matters because FastMCP runs tool
calls on one event loop and the LLM tends to fire several snapshots in
parallel.
"""

from __future__ import annotations

import asyncio
import time
from dataclasses import dataclass
from typing import Awaitable, Callable, Generic, TypeVar

T = TypeVar("T")


@dataclass(frozen=True)
class CacheKey:
    source: str
    symbol: str
    interval: str
    lookback_bucket: int  # lookback_hours rounded to source's granularity


class TTLCache(Generic[T]):
    def __init__(self, ttl_seconds: float) -> None:
        self._ttl = float(ttl_seconds)
        self._entries: dict[CacheKey, tuple[float, T]] = {}
        self._locks: dict[CacheKey, asyncio.Lock] = {}
        self._mu = asyncio.Lock()

    def _lock_for(self, key: CacheKey) -> asyncio.Lock:
        lk = self._locks.get(key)
        if lk is None:
            lk = asyncio.Lock()
            self._locks[key] = lk
        return lk

    async def get_or_fetch(
        self,
        key: CacheKey,
        fetch: Callable[[], Awaitable[T]],
    ) -> tuple[T, float]:
        """Return (value, age_seconds). age=0 on miss, >=0 on hit."""
        now = time.monotonic()
        hit = self._entries.get(key)
        if hit is not None:
            ts, value = hit
            if now - ts < self._ttl:
                return value, now - ts

        async with self._mu:
            lock = self._lock_for(key)

        async with lock:
            # Re-check under the per-key lock — another waiter may have
            # populated while we were queued.
            now = time.monotonic()
            hit = self._entries.get(key)
            if hit is not None:
                ts, value = hit
                if now - ts < self._ttl:
                    return value, now - ts

            value = await fetch()
            now = time.monotonic()
            # Drop what has expired, and idle locks: callers choose the
            # symbols, so both maps would grow for as long as the handler runs.
            for k in [k for k, (ts, _) in self._entries.items() if now - ts >= self._ttl]:
                del self._entries[k]
            for k in [k for k, lk in self._locks.items()
                      if k not in self._entries and k != key and not lk.locked()]:
                del self._locks[k]
            self._entries[key] = (now, value)
            return value, 0.0

    def invalidate(self, key: CacheKey) -> None:
        self._entries.pop(key, None)

    def clear(self) -> None:
        self._entries.clear()
        self._locks.clear()
