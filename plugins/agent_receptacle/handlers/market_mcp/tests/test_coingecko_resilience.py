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

"""Unit tests for CoinGeckoSource's rate-limit defences.

Covers the two layers added on top of the (now landed) "skip
market_chart on want_volume=False" optimisation:

  1. Automatic retry-with-backoff on HTTP 429. Honours `Retry-After`
     when present, else jittered exponential backoff. Most 429s clear
     in a few seconds; without retry they surfaced verbatim to the
     user as "coingecko: rate limited".

  2. Stale-while-rate-limited fallback. After every successful fetch
     the resulting Snapshot is stashed by (coin_id, days). When
     retries are exhausted the source serves the stash instead of
     raising, provided the stash is younger than
     MARKET_MCP_COINGECKO_STALE_MAX_SEC.

The test patches `httpx.AsyncClient.get` directly so we don't talk to
CoinGecko. Each scripted response is a `httpx.Response` so the source's
status_code / headers / json() calls work unchanged.
"""

from __future__ import annotations

import asyncio
import json
import os
import sys
import unittest
from pathlib import Path
from unittest.mock import AsyncMock, patch

# Make the source package importable when run directly.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

# Speed up tests: cap backoff well below 1s so a full retry sweep
# completes in under a second of wall time.
os.environ.setdefault("MARKET_MCP_COINGECKO_MAX_BACKOFF_SEC", "0.05")
os.environ.setdefault("MARKET_MCP_COINGECKO_BACKOFF_SEC", "0.01")
os.environ.setdefault("MARKET_MCP_COINGECKO_RETRIES", "2")
os.environ.setdefault("MARKET_MCP_COINGECKO_STALE_MAX_SEC", "3600")
# Disable the serve-fresh cache for retry/stale-fallback tests — those
# tests rely on the SECOND fetch actually hitting the mocked client to
# observe its response. The cache layer is exercised by the dedicated
# `_test_serve_fresh_*` tests below.
os.environ.setdefault("MARKET_MCP_SERVE_FRESH_SEC", "0")

import httpx  # noqa: E402
from market_mcp.sources.coingecko import CoinGeckoSource  # noqa: E402
from market_mcp.sources.base import SourceError  # noqa: E402


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

def _make_response(status: int, body: object = None,
                   retry_after: str | None = None) -> httpx.Response:
    """Build a synthetic httpx.Response that the source can introspect."""
    request = httpx.Request("GET", "https://api.coingecko.com/api/v3/_")
    content = json.dumps(body if body is not None else []).encode()
    headers = {"content-type": "application/json"}
    if retry_after is not None:
        headers["retry-after"] = retry_after
    return httpx.Response(status, content=content, headers=headers, request=request)


def _ohlc_body() -> list[list[float]]:
    """A minimal but valid OHLC body: timestamps + o/h/l/c per row."""
    base = 1_700_000_000_000
    rows = []
    for i in range(3):
        ts = base + i * 3600_000
        rows.append([ts, 100.0 + i, 101.0 + i, 99.0 + i, 100.5 + i])
    return rows


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

class CoinGeckoResilienceTests(unittest.IsolatedAsyncioTestCase):

    async def test_429_spawns_bg_retry_then_cache_populates(self) -> None:
        """First call gets 429: the synchronous path returns immediately
        with SourceError (no stash) and a background retry task is
        spawned. The bg task makes another HTTP call which succeeds.
        A follow-up fetch sees the populated cache.

        This is the architecture that lets unrelated MCP calls run while
        a slow upstream cool-down is in progress — the C++ mcp_client
        `call_mu_` releases after the first attempt instead of holding
        for the full retry chain."""
        src = CoinGeckoSource()
        try:
            calls: list[str] = []

            async def fake_get(path: str, params: dict | None = None,
                               **kwargs) -> httpx.Response:
                calls.append(path)
                if len(calls) == 1:
                    return _make_response(429, retry_after="0")
                return _make_response(200, _ohlc_body())

            with patch.object(src._client, "get", side_effect=fake_get):
                # First call: no stash, 429 → SourceError fast.
                with self.assertRaisesRegex(SourceError, "rate limited"):
                    await src.fetch("BTC", "1h", 24, want_volume=False)

                # A bg retry task must have been scheduled.
                self.assertEqual(len(src._in_flight_retries), 1,
                                 "expected one bg retry task")
                task = next(iter(src._in_flight_retries.values()))
                await task

                # bg task made one more HTTP call which succeeded.
                self.assertEqual(len(calls), 2,
                                 "expected bg retry to make one more call")
                # Slot cleaned up after completion.
                self.assertEqual(len(src._in_flight_retries), 0)

                # Subsequent fetch hits the now-populated cache. Note we
                # set MARKET_MCP_SERVE_FRESH_SEC=0 at file top, so this
                # would normally re-fetch; explicitly raise serve-fresh
                # to prove the cache hit.
                src._serve_fresh_sec = 300.0
                snap = await src.fetch("BTC", "1h", 24, want_volume=False)
                self.assertEqual(len(calls), 2,
                                 "follow-up must be cache-served")
                self.assertEqual(snap.symbol, "BTC")
                self.assertEqual(len(snap.bars), 3)
        finally:
            await src.aclose()

    async def test_429_with_stash_serves_stale_immediately(self) -> None:
        """With a prior successful stash and a 429 on a new fetch, the
        foreground returns the stale snapshot immediately (no waiting
        for bg retries). The bg task still runs to refresh the cache."""
        src = CoinGeckoSource()
        try:
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(
                                  200, _ohlc_body()))):
                stash = await src.fetch("BTC", "1h", 24, want_volume=False)
            self.assertEqual(len(stash.bars), 3)

            # Now everything 429s. Foreground must still return quickly
            # using the stale stash.
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(
                                  429, retry_after="0"))):
                stale = await src.fetch("BTC", "1h", 24, want_volume=False)
                self.assertEqual(stale.symbol, "BTC")
                self.assertEqual(len(stale.bars), 3)
                # Drain the spawned bg task so it doesn't leak into other
                # tests' event loops.
                if src._in_flight_retries:
                    task = next(iter(src._in_flight_retries.values()))
                    await task
        finally:
            await src.aclose()

    async def test_concurrent_callers_dont_multiply_bg_tasks(self) -> None:
        """When multiple foreground fetches hit a rate-limit on the same
        key, ONLY ONE bg retry task should be spawned — concurrent
        callers should not multiply background traffic."""
        src = CoinGeckoSource()
        try:
            async def all_429(path, params=None, **kw):
                return _make_response(429, retry_after="0")
            with patch.object(src._client, "get", side_effect=all_429):
                # First call seeds the bg task.
                with self.assertRaises(SourceError):
                    await src.fetch("BTC", "1h", 24, want_volume=False)
                self.assertEqual(len(src._in_flight_retries), 1)
                # Second call must NOT spawn another (same key in flight).
                with self.assertRaises(SourceError):
                    await src.fetch("BTC", "1h", 24, want_volume=False)
                self.assertEqual(len(src._in_flight_retries), 1)
                # Drain the bg task.
                task = next(iter(src._in_flight_retries.values()))
                await task
        finally:
            await src.aclose()

    async def test_429_exhausted_serves_stale_if_available(self) -> None:
        """A prior successful fetch stashes the Snapshot; subsequent
        rate-limited fetches return the stash instead of raising."""
        src = CoinGeckoSource()
        try:
            # First fetch succeeds and stashes.
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(200, _ohlc_body()))):
                fresh = await src.fetch("BTC", "1h", 24, want_volume=False)
            self.assertEqual(len(fresh.bars), 3)

            # Second fetch sees 429 on every attempt — stash kicks in.
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(429, retry_after="0"))):
                stale = await src.fetch("BTC", "1h", 24, want_volume=False)

            self.assertEqual(stale.symbol, fresh.symbol)
            self.assertEqual(len(stale.bars), len(fresh.bars))
            # bars match by content — the stash is byte-identical.
            for a, b in zip(stale.bars, fresh.bars):
                self.assertEqual(a, b)
        finally:
            await src.aclose()

    async def test_429_with_no_stash_raises_rate_limited(self) -> None:
        """Without a prior successful fetch, retries-exhausted-429
        surfaces as the pre-fix SourceError. This is the only path
        where the user still sees the rate-limit error — by design."""
        src = CoinGeckoSource()
        try:
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(429, retry_after="0"))):
                with self.assertRaisesRegex(SourceError, "rate limited"):
                    await src.fetch("BTC", "1h", 24, want_volume=False)
        finally:
            await src.aclose()

    # NOTE: A `test_retry_after_header_is_honoured` test existed here for
    # the synchronous-retry design. With the background-retry refactor,
    # Retry-After parsing has been removed from the hot path — the
    # foreground returns stale/error fast and the bg task uses fixed
    # `MARKET_MCP_COINGECKO_BACKOFF_SEC` between attempts. Honouring
    # Retry-After in the bg loop is a future enhancement (would require
    # re-introducing _parse_retry_after into _bg_retry); operators tune
    # via the backoff env var in the meantime.

    async def test_5xx_also_uses_stale_fallback(self) -> None:
        """A 500/503 during CoinGecko maintenance is just as fatal to
        the predict path as a 429. Stale fallback covers that too."""
        src = CoinGeckoSource()
        try:
            # Stash a fresh snapshot.
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(200, _ohlc_body()))):
                await src.fetch("BTC", "1h", 24, want_volume=False)

            # Now CoinGecko is having a bad time.
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(503))):
                snap = await src.fetch("BTC", "1h", 24, want_volume=False)

            self.assertEqual(snap.symbol, "BTC")
            self.assertEqual(len(snap.bars), 3)
        finally:
            await src.aclose()

    async def test_404_does_not_use_stale_fallback(self) -> None:
        """A 404 means 'unknown symbol' — serving stale data would be
        worse than failing, because the symbol genuinely doesn't exist
        on CoinGecko any more. The 404 path must remain a hard error."""
        src = CoinGeckoSource()
        try:
            # Pre-populate a stale stash so we can prove it's NOT used.
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(200, _ohlc_body()))):
                await src.fetch("BTC", "1h", 24, want_volume=False)

            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(404))):
                with self.assertRaisesRegex(SourceError, "unknown symbol"):
                    await src.fetch("BTC", "1h", 24, want_volume=False)
        finally:
            await src.aclose()

    async def test_serve_fresh_skips_http_within_threshold(self) -> None:
        """When _last_good is younger than _serve_fresh_sec, a follow-up
        fetch returns the cached Snapshot without any HTTP call. This is
        the dominant rate-limit pressure reducer (5-min default in prod;
        0 in this test file so other tests aren't affected — we override
        per-test here)."""
        src = CoinGeckoSource()
        src._serve_fresh_sec = 300.0  # 5-min window
        try:
            call_count = 0

            async def counting_get(path: str, params: dict | None = None,
                                   **kwargs) -> httpx.Response:
                nonlocal call_count
                call_count += 1
                return _make_response(200, _ohlc_body())

            with patch.object(src._client, "get", side_effect=counting_get):
                await src.fetch("BTC", "1h", 24, want_volume=False)
                self.assertEqual(call_count, 1, "first fetch hits upstream")
                # Second fetch within the 5-min window must NOT hit upstream.
                await src.fetch("BTC", "1h", 24, want_volume=False)
                self.assertEqual(call_count, 1,
                                 "second fetch must be cache-served")
                # Third — same key, different interval label. Cache still
                # serves; the Snapshot is re-labeled on the way out.
                snap = await src.fetch("BTC", "4h", 24, want_volume=False)
                self.assertEqual(call_count, 1,
                                 "different label, same bucket: cache hit")
                self.assertEqual(snap.interval, "4h")
        finally:
            await src.aclose()

    async def test_single_flight_collapses_concurrent_fetches(self) -> None:
        """Two concurrent fetches for the same (coin_id, days) must
        collapse to ONE upstream HTTP call. The slow first call holds
        the per-key lock; the second blocks on it; when the lock
        releases, the second reads from cache."""
        src = CoinGeckoSource()
        src._serve_fresh_sec = 300.0
        try:
            call_count = 0
            release = asyncio.Event()

            async def slow_get(path: str, params: dict | None = None,
                               **kwargs) -> httpx.Response:
                nonlocal call_count
                call_count += 1
                # Hold the first call open until the test releases it,
                # so the second fetch is guaranteed to be in flight
                # behind the per-key lock.
                if call_count == 1:
                    await release.wait()
                return _make_response(200, _ohlc_body())

            with patch.object(src._client, "get", side_effect=slow_get):
                f1 = asyncio.create_task(
                    src.fetch("BTC", "1h", 24, want_volume=False))
                f2 = asyncio.create_task(
                    src.fetch("BTC", "1h", 24, want_volume=False))
                # Give f2 a moment to reach the per-key lock.
                await asyncio.sleep(0.01)
                release.set()
                snap1, snap2 = await asyncio.gather(f1, f2)

            self.assertEqual(call_count, 1,
                             "concurrent fetches must share one HTTP call")
            self.assertEqual(snap1.symbol, "BTC")
            self.assertEqual(snap2.symbol, "BTC")
        finally:
            await src.aclose()

    async def test_transport_error_uses_stale_fallback(self) -> None:
        """Connection / TLS / timeout errors are just as user-visible
        as a 429 from the LLM's perspective. Stale fallback applies."""
        src = CoinGeckoSource()
        try:
            with patch.object(src._client, "get",
                              AsyncMock(return_value=_make_response(200, _ohlc_body()))):
                await src.fetch("BTC", "1h", 24, want_volume=False)

            transport_error = httpx.ConnectError("dns timeout")
            with patch.object(src._client, "get",
                              AsyncMock(side_effect=transport_error)):
                snap = await src.fetch("BTC", "1h", 24, want_volume=False)

            self.assertEqual(snap.symbol, "BTC")
            self.assertEqual(len(snap.bars), 3)
        finally:
            await src.aclose()


if __name__ == "__main__":
    unittest.main(verbosity=2)
