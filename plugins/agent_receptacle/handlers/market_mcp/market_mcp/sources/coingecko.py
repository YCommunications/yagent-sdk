# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""CoinGecko OHLC source.

Two CoinGecko endpoints are blended:

  * /coins/{id}/ohlc            — canonical o/h/l/c (no volume).
    Granularity is FIXED by `days`:
        days <= 1   →  30-min candles
        days <= 7   →   4-hour candles
        days >  7   →   4-day candles

  * /coins/{id}/market_chart    — prices + total_volumes time-series.
    We align its volume points onto the OHLC timestamps to fill `v`.

This means the caller's `interval` is advisory for CoinGecko — we always
return whatever granularity the OHLC endpoint chooses. The plan's
contract permits this (snapshot is "real-time + historical OHLCV"); the
exact bar width is reported in the surrounding `as_of` metadata. The
warnings list flags any mismatch so the Analyst can downsample if it
cares.

Free tier: no API key, ~30 req/min. The market_mcp.cache layer (60 s
TTL) absorbs most of the load, but bursty Analyst sessions (snapshot →
forecast → correlate, repeated across symbols) still trip 429s. Two
defences layered here:

  1. **Retry with backoff on 429** inside `_get_with_retry`. Honours
     the `Retry-After` header when present, otherwise uses jittered
     exponential backoff. Most 429s are momentary spikes that clear in
     a few seconds, so this transparently recovers without bubbling up
     to the user.

  2. **Stale-while-rate-limited** via `_last_good`. On every successful
     `fetch()` we stash the resulting Snapshot keyed by (coin_id, days).
     If retries are exhausted AND a stash entry exists that's recent
     enough (within `MARKET_MCP_COINGECKO_STALE_MAX_SEC`, default 1 h),
     we return the stale Snapshot instead of raising. The user sees
     "forecast succeeded with slightly older data" rather than
     "rate-limited, retry later" — a strictly better failure mode for
     the predict path.
"""

from __future__ import annotations

import asyncio
import datetime as dt
import logging
import os
import random
import time

import httpx

from .base import Bar, Snapshot, SourceError

log = logging.getLogger("market_mcp.coingecko")

# Curated mapping for the tickers the Analyst is likely to ask about.
# Anything not here either passes through (lowercased) as the CoinGecko
# slug, or fails with SourceError — both are acceptable for MVP.
_TICKER_TO_ID: dict[str, str] = {
    "BTC":  "bitcoin",
    "ETH":  "ethereum",
    "SOL":  "solana",
    "USDT": "tether",
    "USDC": "usd-coin",
    "BNB":  "binancecoin",
    "XRP":  "ripple",
    "ADA":  "cardano",
    "DOGE": "dogecoin",
    "TRX":  "tron",
    "AVAX": "avalanche-2",
    "DOT":  "polkadot",
    "MATIC": "matic-network",
    "LINK": "chainlink",
    "LTC":  "litecoin",
    "BCH":  "bitcoin-cash",
    "ATOM": "cosmos",
}


def _days_for_lookback(lookback_hours: int) -> int:
    if lookback_hours <= 24:
        return 1
    if lookback_hours <= 24 * 7:
        return 7
    if lookback_hours <= 24 * 30:
        return 30
    return min(365, lookback_hours // 24 + 1)


def _iso_utc(ms: int) -> str:
    return (
        dt.datetime.fromtimestamp(ms / 1000.0, tz=dt.timezone.utc)
        .replace(microsecond=0)
        .isoformat()
        .replace("+00:00", "Z")
    )


class CoinGeckoSource:
    name = "coingecko"

    def __init__(self, base_url: str = "https://api.coingecko.com/api/v3") -> None:
        timeout = float(os.environ.get("MARKET_MCP_HTTP_TIMEOUT_SEC", "15"))
        self._client = httpx.AsyncClient(
            base_url=base_url,
            timeout=httpx.Timeout(timeout),
            headers={"accept": "application/json",
                     "user-agent": "y-vault-market_mcp/0.1"},
        )
        # Retry budget for 429 responses. Default is FIVE retries (= up to
        # six total attempts per request). With the fixed 30 s backoff
        # the worst-case retry latency is ~150 s. The C++ alerts evaluator
        # bumps its mcp.call timeout floor to 180 s to fit this — see
        # plugins/agent_receptacle/src/alerts.cpp (the call_raw timeout
        # comment); user-facing /chat tool calls happen on a separate
        # MCP server (market_mcp's own process) so they're not blocked
        # by a watch_eval_mcp retry chain.
        self._max_retries = max(
            0, int(os.environ.get("MARKET_MCP_COINGECKO_RETRIES", "5")))
        # Fixed 30 s between retries. The exponential backoff (0.5,1,2,4,5 s)
        # the original code used was too aggressive — at ~12 s total for
        # 5 retries it was below CoinGecko's typical cool-down window
        # (their free-tier 429s often recur for ~30-60 s). 30 s spacing
        # gives the upstream a real chance to clear.
        self._retry_backoff_sec = float(
            os.environ.get("MARKET_MCP_COINGECKO_BACKOFF_SEC", "30"))
        # Cap on any single backoff sleep. Raised to 60 s so the 30 s
        # default isn't clamped; a wildly long Retry-After header still
        # gets clamped here so we don't pin the FastMCP event loop.
        self._max_backoff_sec = float(
            os.environ.get("MARKET_MCP_COINGECKO_MAX_BACKOFF_SEC", "60.0"))
        # Serve-fresh threshold: if `_last_good[key]` is younger than
        # this, fetch() returns the cached Snapshot WITHOUT making any
        # HTTP request. This is the dominant rate-limit pressure reducer:
        # at 60 s tick intervals with a 5-min threshold, the evaluator
        # hits CoinGecko at most every 5 ticks per symbol = 1 call per
        # 5 min per symbol on the steady-state path. For 6 watches that's
        # 1.2 upstream calls/min, well under CoinGecko's free-tier
        # 30/min/IP budget.
        self._serve_fresh_sec = float(
            os.environ.get("MARKET_MCP_SERVE_FRESH_SEC", "300"))
        # If retries are exhausted AND a `_last_good` entry exists
        # younger than this many seconds, return it instead of raising.
        # 1 hour is a reasonable trade-off for the forecast path: bars
        # are 4h+ wide on the long-lookback endpoints anyway, so stale
        # data within an hour is barely distinguishable from fresh.
        self._stale_max_sec = float(
            os.environ.get("MARKET_MCP_COINGECKO_STALE_MAX_SEC", "3600"))
        # Last successful Snapshot per (coin_id, days). Bounded by the
        # number of unique symbols × lookback buckets — small enough
        # that a hard cap isn't needed in practice.
        self._last_good: dict[tuple[str, int], tuple[float, Snapshot]] = {}
        # Single-flight: per-(coin_id, days) lock so concurrent fetches
        # for the same key (e.g. multiple watches on BTC arriving in the
        # same tick) collapse to ONE upstream HTTP call. The second
        # caller blocks on the lock; when it acquires, the cache has
        # been populated by the first and the serve-fresh check returns
        # immediately. Matches the user-requested "if retry call is
        # pending and new is received use the same pending call".
        self._per_key_locks: dict[tuple[str, int], asyncio.Lock] = {}
        self._locks_mu = asyncio.Lock()
        # Background retry tasks indexed by key. When a fetch hits a 429,
        # the synchronous path returns stale/error fast (so the C++
        # mcp_client call_mu_ releases promptly) and a Task is spawned
        # here that runs the 5×30 s retry loop independently. Subsequent
        # fetches for the same key, while the bg retry is in flight,
        # serve the stale stash without contending for the network at
        # all. On completion the task removes itself from this dict in
        # its finally clause.
        self._in_flight_retries: dict[tuple[str, int], asyncio.Task] = {}

    async def aclose(self) -> None:
        await self._client.aclose()

    def _coingecko_id(self, symbol: str) -> str:
        return _TICKER_TO_ID.get(symbol.upper(), symbol.lower())

    @staticmethod
    def _parse_retry_after(value: str | None) -> float | None:
        """Return the Retry-After header as seconds-from-now, or None.

        CoinGecko commonly sends an integer-seconds value; the HTTP spec
        also allows an HTTP-date, which we don't bother parsing — a
        date-form Retry-After is rare enough that the jittered backoff
        fallback is fine for those.
        """
        if not value:
            return None
        try:
            return max(0.0, float(value))
        except ValueError:
            return None

    def _backoff_seconds(self, attempt: int) -> float:
        """Fixed 30 s backoff with up to 250 ms of jitter to detune
        retry collisions between concurrent fetches (e.g. two evaluator
        ticks racing on different symbols whose cool-down windows
        happen to align).

        `attempt` is accepted for API compatibility with the previous
        exponential schedule; the fixed cadence ignores it. Clamped to
        `_max_backoff_sec` so a wildly large config value can't pin the
        event loop."""
        del attempt
        delay = self._retry_backoff_sec + random.uniform(0.0, 0.25)
        return min(self._max_backoff_sec, delay)

    async def _get_once(
        self,
        path: str,
        params: dict,
    ) -> httpx.Response:
        """GET `path` ONCE. No retries — the retry chain is owned by the
        background task `_bg_retry` so the synchronous caller (held under
        the C++ mcp_client `call_mu_`) returns within one network RTT
        even when CoinGecko is rate-limiting. This is the design change
        that decouples upstream cool-downs from `call_mu_` hold time."""
        return await self._client.get(path, params=params)

    def _stash_last_good(self, key: tuple[str, int], snap: Snapshot) -> None:
        self._last_good[key] = (time.monotonic(), snap)

    def _parse_to_snapshot(
        self,
        symbol_upper: str,
        interval: str,
        ohlc_r: httpx.Response,
        mc_r: httpx.Response | None,
    ) -> Snapshot:
        """Build a Snapshot from a paired (OHLC, market_chart) HTTP
        response. Shared by the synchronous success path and the
        background retry path so both write identical entries to the
        `_last_good` stash."""
        if mc_r is None or mc_r.status_code >= 400:
            volumes_by_ts: dict[int, float] = {}
        else:
            mc = mc_r.json()
            volumes_by_ts = {
                int(ts): float(v) for ts, v in mc.get("total_volumes", [])
            }

        rows = ohlc_r.json()
        if not isinstance(rows, list):
            raise SourceError(
                f"coingecko ohlc: unexpected body type {type(rows).__name__}")

        bars: list[Bar] = []
        for row in rows:
            if not isinstance(row, list) or len(row) < 5:
                continue
            ts_ms = int(row[0])
            o, h, l, c = (float(row[1]), float(row[2]),
                          float(row[3]), float(row[4]))
            v = volumes_by_ts.get(ts_ms, 0.0)
            if v == 0.0 and volumes_by_ts:
                nearest = min(volumes_by_ts.keys(),
                              key=lambda k: abs(k - ts_ms))
                if abs(nearest - ts_ms) <= 6 * 3600 * 1000:
                    v = volumes_by_ts[nearest]
            bars.append(Bar(ts=_iso_utc(ts_ms), o=o, h=h, l=l, c=c, v=v))
        return Snapshot(symbol=symbol_upper, interval=interval, bars=bars)

    def _spawn_bg_retry(
        self,
        symbol_upper: str,
        interval: str,
        coin_id: str,
        days: int,
        stale_key: tuple[str, int],
        want_volume: bool,
    ) -> None:
        """Schedule a background retry chain for `stale_key`. Idempotent
        per key — repeated calls while one is already pending are
        no-ops, so concurrent watches don't multiply the bg traffic.
        Returns immediately; the caller does NOT await the task."""
        if stale_key in self._in_flight_retries:
            return
        task = asyncio.create_task(
            self._bg_retry(symbol_upper, interval, coin_id, days,
                           stale_key, want_volume))
        self._in_flight_retries[stale_key] = task

    async def _bg_retry(
        self,
        symbol_upper: str,
        interval: str,
        coin_id: str,
        days: int,
        stale_key: tuple[str, int],
        want_volume: bool,
    ) -> None:
        """Background retry loop. Runs up to `_max_retries` attempts at
        `_retry_backoff_sec` apart. On any success, stashes the snapshot
        and exits. On any non-429 error, exits without retrying
        (transport errors and 5xx don't heal on this schedule).
        Cleans up `_in_flight_retries[stale_key]` in `finally`.
        """
        try:
            for attempt in range(self._max_retries):
                delay = self._backoff_seconds(attempt)
                log.info(
                    "coingecko: bg retry %d/%d for %s in %.1fs",
                    attempt + 1, self._max_retries, stale_key, delay)
                await asyncio.sleep(delay)
                try:
                    ohlc_r = await self._get_once(
                        f"/coins/{coin_id}/ohlc",
                        params={"vs_currency": "usd", "days": days},
                    )
                    mc_r: httpx.Response | None = None
                    if want_volume:
                        mc_r = await self._get_once(
                            f"/coins/{coin_id}/market_chart",
                            params={"vs_currency": "usd", "days": days},
                        )
                except httpx.HTTPError as e:
                    log.warning(
                        "coingecko: bg retry transport error for %s: %s",
                        stale_key, e)
                    return
                # 429 again — keep going to the next attempt.
                if ohlc_r.status_code == 429 or (
                    mc_r is not None and mc_r.status_code == 429
                ):
                    continue
                # Non-429 error — give up, the next foreground fetch will
                # surface it cleanly.
                if ohlc_r.status_code >= 400:
                    log.warning(
                        "coingecko: bg retry got HTTP %d for %s",
                        ohlc_r.status_code, stale_key)
                    return
                # Success — stash and exit.
                try:
                    snap = self._parse_to_snapshot(
                        symbol_upper, interval, ohlc_r, mc_r)
                    self._stash_last_good(stale_key, snap)
                    log.info(
                        "coingecko: bg retry succeeded for %s on attempt %d",
                        stale_key, attempt + 1)
                except SourceError as e:
                    log.warning(
                        "coingecko: bg retry parse error for %s: %s",
                        stale_key, e)
                return
            log.warning(
                "coingecko: bg retries exhausted for %s after %d attempts",
                stale_key, self._max_retries)
        finally:
            self._in_flight_retries.pop(stale_key, None)

    def _try_fresh(self, key: tuple[str, int]) -> Snapshot | None:
        """Return the cached Snapshot if it's younger than the
        serve-fresh threshold (default 5 min). Used to short-circuit
        the fetch path WITHOUT making any HTTP request — the dominant
        rate-limit pressure reducer."""
        entry = self._last_good.get(key)
        if entry is None:
            return None
        ts, snap = entry
        if time.monotonic() - ts < self._serve_fresh_sec:
            return snap
        return None

    async def _per_key_lock(self, key: tuple[str, int]) -> asyncio.Lock:
        """Lazily allocate a per-key Lock. Concurrent fetches for the
        same (coin_id, days) serialize through this lock so the second
        caller sees the cache the first populated, instead of issuing
        a duplicate HTTP call."""
        async with self._locks_mu:
            lk = self._per_key_locks.get(key)
            if lk is None:
                lk = asyncio.Lock()
                self._per_key_locks[key] = lk
            return lk

    @staticmethod
    def _reannotate(snap: Snapshot, symbol: str, interval: str) -> Snapshot:
        """Cached snapshots carry the first caller's (symbol, interval)
        labels. Re-stamp them so a second caller asking for the same
        bucket but different interval sees its own label without a
        re-fetch. The bars themselves are byte-identical."""
        sym_up = symbol.upper()
        if snap.symbol == sym_up and snap.interval == interval:
            return snap
        return Snapshot(symbol=sym_up, interval=interval, bars=snap.bars)

    def _try_stale(self, key: tuple[str, int]) -> Snapshot | None:
        """Return a recent-enough stashed Snapshot, or None if there is
        no stash or it's older than `_stale_max_sec`."""
        entry = self._last_good.get(key)
        if entry is None:
            return None
        ts, snap = entry
        age = time.monotonic() - ts
        if age > self._stale_max_sec:
            return None
        log.warning(
            "coingecko rate-limited; serving stale snapshot for %s "
            "(age=%.0fs, max=%.0fs)",
            key, age, self._stale_max_sec)
        return snap

    async def fetch(
        self,
        symbol: str,
        interval: str,
        lookback_hours: int,
        want_volume: bool = True,
    ) -> Snapshot:
        coin_id = self._coingecko_id(symbol)
        days = _days_for_lookback(lookback_hours)
        stale_key = (coin_id, days)

        # Fast path: if a recent fetch is in cache and is YOUNGER than
        # the serve-fresh threshold, return it without ANY HTTP work.
        # No lock needed for the read — _last_good is mutated only
        # under the per-key lock below; in the rare race where two
        # readers see "no fresh entry" and both proceed, the per-key
        # lock serializes them and the second re-checks the cache.
        fresh = self._try_fresh(stale_key)
        if fresh is not None:
            return self._reannotate(fresh, symbol, interval)

        # Single-flight: only one fetch per (coin_id, days) at a time.
        # The second caller blocks here; when it acquires the lock, the
        # cache is either populated (we hit _try_fresh below) or the
        # first fetch failed (we fall through and try ourselves).
        lock = await self._per_key_lock(stale_key)
        async with lock:
            fresh = self._try_fresh(stale_key)
            if fresh is not None:
                return self._reannotate(fresh, symbol, interval)
            return await self._fetch_locked(symbol, interval, coin_id, days,
                                            stale_key, want_volume)

    async def _fetch_locked(
        self,
        symbol: str,
        interval: str,
        coin_id: str,
        days: int,
        stale_key: tuple[str, int],
        want_volume: bool,
    ) -> Snapshot:
        # ONE synchronous HTTP attempt. If it 429s, we hand the retry
        # chain off to a background asyncio Task and return stale/error
        # immediately — so the C++ mcp_client `call_mu_` on the
        # watch_eval_mcp server releases within ~1 network RTT instead
        # of holding for 150 s of retries. This is what makes parallel
        # MCP calls (and the analyst's tool loop) responsive while a
        # CoinGecko cool-down is in progress.
        #
        # If a bg retry is ALREADY in flight for this key, don't add a
        # second sync attempt — just serve stale or fast-fail. The bg
        # task will populate the cache when CoinGecko clears.
        if stale_key in self._in_flight_retries:
            stale = self._try_stale(stale_key)
            if stale is not None:
                return self._reannotate(stale, symbol, interval)
            raise SourceError(
                "coingecko: rate limited; retry in progress in background")

        try:
            ohlc_r = await self._get_once(
                f"/coins/{coin_id}/ohlc",
                params={"vs_currency": "usd", "days": days},
            )
            mc_r: httpx.Response | None = None
            if want_volume:
                mc_r = await self._get_once(
                    f"/coins/{coin_id}/market_chart",
                    params={"vs_currency": "usd", "days": days},
                )
        except httpx.HTTPError as e:
            # httpx timeout/connection errors often stringify to ""; include
            # the exception type so "coingecko transport:" isn't a dead end.
            # Stale fallback also applies here: a connection blip
            # immediately after a successful fetch is the same UX problem
            # as a 429, and the stash is the same answer.
            stale = self._try_stale(stale_key)
            if stale is not None:
                return self._reannotate(stale, symbol, interval)
            raise SourceError(
                f"coingecko transport: {type(e).__name__}: {e}".rstrip(": ")
            ) from e

        if ohlc_r.status_code == 404:
            raise SourceError(f"coingecko: unknown symbol '{symbol}'")
        # 429 on the first attempt: hand off to background retries and
        # return stale-or-fast-error so the caller doesn't sit holding
        # the C++ call_mu_.
        if ohlc_r.status_code == 429 or (mc_r is not None and mc_r.status_code == 429):
            self._spawn_bg_retry(symbol.upper(), interval, coin_id, days,
                                 stale_key, want_volume)
            stale = self._try_stale(stale_key)
            if stale is not None:
                return self._reannotate(stale, symbol, interval)
            raise SourceError(
                "coingecko: rate limited; "
                f"{self._max_retries} retries scheduled in background "
                "(call again in ~30 s)"
            )
        if ohlc_r.status_code >= 400:
            # Other 4xx/5xx errors on the OHLC endpoint are also worth
            # falling back to stale data for — a 503 during CoinGecko
            # maintenance shouldn't kill the predict path either.
            stale = self._try_stale(stale_key)
            if stale is not None:
                return self._reannotate(stale, symbol, interval)
            raise SourceError(f"coingecko ohlc: HTTP {ohlc_r.status_code}")

        snap = self._parse_to_snapshot(symbol.upper(), interval, ohlc_r, mc_r)
        # Stash AFTER a fully-successful build so a partial-failure
        # parse error doesn't poison the stale stash with an empty bars
        # list. Note: we deliberately do NOT stash the want_volume=False
        # responses under a separate key — bars are identical regardless,
        # and the volume field differs only by being zero. A subsequent
        # snapshot caller asking for volume will hit the cache layer
        # (server.py:_bucket_for) before reaching us; if they MISS the
        # cache and we serve them a stale want_volume=False stash, the
        # downstream consumer sees v=0 — same as the existing degraded
        # case in the success path. Acceptable trade-off.
        self._stash_last_good(stale_key, snap)
        return snap
