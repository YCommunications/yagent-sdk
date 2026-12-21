# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Yahoo Finance source via yfinance.

yfinance is synchronous (HTTP + pandas) so every fetch runs in a thread
pool — never on FastMCP's event loop. The plan's intervals map to
yfinance's accepted strings cleanly:

    plan      yfinance     period limit
    1m        1m           7d
    5m        5m           60d
    15m       15m          60d
    1h        60m          730d   (we lie to the caller and report "1h")
    1d        1d           any

When the requested lookback exceeds Yahoo's per-interval limit we clip
to the limit and emit a warning so the Analyst can adjust.
"""

from __future__ import annotations

import asyncio
import datetime as dt
import logging
import math
import os
import random
import time
from typing import Any

from .base import Bar, Snapshot, SourceError

log = logging.getLogger("market_mcp.yahoo")


def _looks_rate_limited(err: BaseException) -> bool:
    """Heuristic: did this exception come from a rate-limit response?

    yfinance hides the underlying HTTP transport, so we can't read a
    status code directly. In practice the rate-limit signal surfaces as:
      * yfinance>=0.2.40 — exception classes named YFRateLimitError or
        messages literally containing "rate limit".
      * older yfinance — urllib HTTPError with "429" in the message, or
        a curl_cffi error mentioning "Too Many Requests".
    Match any of those textual fingerprints. Anything else (NaN rows,
    unknown ticker, schema mismatch) is NOT retried — those won't get
    better by waiting.
    """
    name = type(err).__name__.lower()
    if "ratelimit" in name:
        return True
    msg = str(err).lower()
    return ("rate limit" in msg
            or "too many requests" in msg
            or "429" in msg)

_INTERVAL_MAP: dict[str, tuple[str, int]] = {
    # plan_interval -> (yfinance_interval, max_lookback_hours)
    "1m":  ("1m",  7  * 24),
    "5m":  ("5m",  60 * 24),
    "15m": ("15m", 60 * 24),
    "1h":  ("60m", 730 * 24),
    "1d":  ("1d",  365 * 24 * 10),
}


def _yf_period(hours: int) -> str:
    """yfinance accepts d/mo/y suffixes; pick the smallest fitting."""
    if hours <= 24:
        return "1d"
    days = math.ceil(hours / 24)
    if days <= 5:
        return f"{days}d"
    if days <= 30:
        return "1mo"
    if days <= 90:
        return "3mo"
    if days <= 180:
        return "6mo"
    if days <= 365:
        return "1y"
    if days <= 365 * 2:
        return "2y"
    if days <= 365 * 5:
        return "5y"
    return "max"


def _iso_utc_from_pandas(ts: Any) -> str:
    """yfinance returns tz-aware (or tz-naive US/Eastern) pandas
    Timestamps. We coerce to UTC ISO-8601 with a Z suffix."""
    if hasattr(ts, "to_pydatetime"):
        py = ts.to_pydatetime()
    else:
        py = ts
    if isinstance(py, dt.datetime):
        if py.tzinfo is None:
            py = py.replace(tzinfo=dt.timezone.utc)
        else:
            py = py.astimezone(dt.timezone.utc)
        return py.replace(microsecond=0).isoformat().replace("+00:00", "Z")
    return str(ts)


class YahooSource:
    name = "yahoo"

    def __init__(self) -> None:
        # Defer the yfinance import so the module loads even when the
        # dep isn't installed — we only fail when fetch() is actually
        # called, which lets register.sh probe for capability without
        # an import crash.
        self._yf = None
        self._yf_err: Exception | None = None
        timeout = float(os.environ.get("MARKET_MCP_HTTP_TIMEOUT_SEC", "15"))
        self._fetch_timeout = timeout
        # Retry budget for rate-limited yfinance calls. Matches the
        # CoinGecko defaults: 5 retries × fixed 30 s between attempts.
        # Yahoo's rate-limit cool-downs are similar to CoinGecko's
        # (transient bursts clear in ~30 s), so the same cadence applies.
        self._max_retries = max(
            0, int(os.environ.get("MARKET_MCP_YAHOO_RETRIES", "5")))
        self._retry_backoff_sec = float(
            os.environ.get("MARKET_MCP_YAHOO_BACKOFF_SEC", "30"))
        self._max_backoff_sec = float(
            os.environ.get("MARKET_MCP_YAHOO_MAX_BACKOFF_SEC", "60.0"))
        # Serve-fresh threshold: see CoinGeckoSource for the rationale.
        # 5 min by default keeps the evaluator at ~1.2 upstream calls/min
        # for a 6-watch list, well under Yahoo's loose throttle.
        self._serve_fresh_sec = float(
            os.environ.get("MARKET_MCP_SERVE_FRESH_SEC", "300"))
        self._stale_max_sec = float(
            os.environ.get("MARKET_MCP_YAHOO_STALE_MAX_SEC", "3600"))
        # `_last_good` is keyed by (symbol_upper, interval, lookback_hours)
        # since Yahoo's intervals are honoured (unlike CoinGecko's
        # day-bucketed OHLC). Two callers asking for the same symbol +
        # interval + lookback share the cache; different intervals do not.
        self._last_good: dict[
            tuple[str, str, int], tuple[float, Snapshot]] = {}
        # Single-flight: one fetch per (symbol, interval, lookback) at a
        # time. Concurrent watches on the same key serialize through
        # this lock; the second caller hits the freshly-populated cache.
        self._per_key_locks: dict[tuple[str, str, int], asyncio.Lock] = {}
        self._locks_mu = asyncio.Lock()
        # Background retry tasks indexed by key. See CoinGeckoSource for
        # the architectural reasoning: a rate-limited fetch returns
        # stale-or-fast-error immediately so the caller (and the C++
        # mcp_client mutex on its watch_eval_mcp side) doesn't sit
        # blocked through the retry cool-down; the retries continue in
        # background and populate the cache for the next caller.
        self._in_flight_retries: dict[tuple[str, str, int], asyncio.Task] = {}

    def _backoff_seconds(self, attempt: int) -> float:
        """Fixed 30 s backoff with jitter. See CoinGeckoSource for the
        rationale; the exponential schedule we used originally was too
        aggressive vs. Yahoo's typical cool-down."""
        del attempt
        delay = self._retry_backoff_sec + random.uniform(0.0, 0.25)
        return min(self._max_backoff_sec, delay)

    def _try_fresh(
        self, key: tuple[str, str, int]
    ) -> Snapshot | None:
        entry = self._last_good.get(key)
        if entry is None:
            return None
        ts, snap = entry
        if time.monotonic() - ts < self._serve_fresh_sec:
            return snap
        return None

    def _try_stale(
        self, key: tuple[str, str, int]
    ) -> Snapshot | None:
        entry = self._last_good.get(key)
        if entry is None:
            return None
        ts, snap = entry
        age = time.monotonic() - ts
        if age > self._stale_max_sec:
            return None
        log.warning(
            "yahoo rate-limited; serving stale snapshot for %s "
            "(age=%.0fs, max=%.0fs)",
            key, age, self._stale_max_sec)
        return snap

    def _stash_last_good(
        self, key: tuple[str, str, int], snap: Snapshot
    ) -> None:
        self._last_good[key] = (time.monotonic(), snap)

    async def _per_key_lock(
        self, key: tuple[str, str, int]
    ) -> asyncio.Lock:
        async with self._locks_mu:
            lk = self._per_key_locks.get(key)
            if lk is None:
                lk = asyncio.Lock()
                self._per_key_locks[key] = lk
            return lk

    def _ensure_yf(self) -> Any:
        if self._yf is not None:
            return self._yf
        try:
            import yfinance  # type: ignore
            self._yf = yfinance
            return yfinance
        except Exception as e:
            self._yf_err = e
            raise SourceError(f"yfinance not available: {e}") from e

    async def aclose(self) -> None:
        # yfinance owns its own pooled session; nothing to close.
        return

    @staticmethod
    def _reannotate(snap: Snapshot, symbol: str, interval: str) -> Snapshot:
        sym_up = symbol.upper()
        if snap.symbol == sym_up and snap.interval == interval:
            return snap
        return Snapshot(symbol=sym_up, interval=interval, bars=snap.bars)

    async def fetch(
        self,
        symbol: str,
        interval: str,
        lookback_hours: int,
        want_volume: bool = True,
    ) -> Snapshot:
        # Yahoo returns volume in the same history() call, so want_volume is
        # a no-op here — accepted only to satisfy the Source protocol.
        del want_volume
        if interval not in _INTERVAL_MAP:
            raise SourceError(f"yahoo: unsupported interval '{interval}'")

        key = (symbol.upper(), interval, int(lookback_hours))

        # Fast path: serve from cache if younger than the serve-fresh
        # threshold (5 min default). No HTTP work, no yfinance load.
        fresh = self._try_fresh(key)
        if fresh is not None:
            return self._reannotate(fresh, symbol, interval)

        # Single-flight: concurrent fetches for the same key share one
        # upstream call. Second caller re-checks the cache after acquiring.
        lock = await self._per_key_lock(key)
        async with lock:
            fresh = self._try_fresh(key)
            if fresh is not None:
                return self._reannotate(fresh, symbol, interval)
            return await self._fetch_locked(
                symbol, interval, lookback_hours, key)

    def _blocking_fetch(
        self,
        symbol: str,
        interval: str,
        lookback_hours: int,
    ) -> list[Bar]:
        """The yfinance blocking call body. Pulled out so the bg retry
        task can reuse the exact same code path as the foreground."""
        yf_iv, max_hours = _INTERVAL_MAP[interval]
        clamped_hours = min(lookback_hours, max_hours)
        period = _yf_period(clamped_hours)
        yf = self._ensure_yf()
        ticker = yf.Ticker(symbol)
        df = ticker.history(period=period, interval=yf_iv,
                            auto_adjust=False)
        if df is None or df.empty:
            raise SourceError(f"yahoo: no data for '{symbol}'")
        bars: list[Bar] = []
        cols = {c.lower(): c for c in df.columns}
        need = ("open", "high", "low", "close", "volume")
        missing = [n for n in need if n not in cols]
        if missing:
            raise SourceError(f"yahoo: missing columns {missing}")
        for idx, row in df.iterrows():
            try:
                bars.append(Bar(
                    ts=_iso_utc_from_pandas(idx),
                    o=float(row[cols["open"]]),
                    h=float(row[cols["high"]]),
                    l=float(row[cols["low"]]),
                    c=float(row[cols["close"]]),
                    v=float(row[cols["volume"]]),
                ))
            except (TypeError, ValueError):
                # Skip rows with NaN (Yahoo emits these around halts/splits)
                continue
        if not bars:
            raise SourceError(f"yahoo: all rows for '{symbol}' were NaN")
        return bars

    async def _fetch_locked(
        self,
        symbol: str,
        interval: str,
        lookback_hours: int,
        key: tuple[str, str, int],
    ) -> Snapshot:
        # If a bg retry is already chasing this key, don't queue another
        # synchronous attempt — serve stale or fast-fail so the caller's
        # mutex releases.
        if key in self._in_flight_retries:
            stale = self._try_stale(key)
            if stale is not None:
                return self._reannotate(stale, symbol, interval)
            raise SourceError(
                "yahoo: rate limited; retry in progress in background")

        # ONE synchronous attempt. On rate-limit-shaped failure, hand off
        # to the bg retry task and return stale/error fast.
        try:
            bars = await asyncio.wait_for(
                asyncio.to_thread(
                    self._blocking_fetch, symbol, interval, lookback_hours),
                timeout=self._fetch_timeout,
            )
        except asyncio.TimeoutError as e:
            raise SourceError(
                f"yahoo: timeout fetching '{symbol}'") from e
        except SourceError as e:
            cause = e.__cause__ or e
            if not _looks_rate_limited(cause):
                raise
            self._spawn_bg_retry(symbol, interval, lookback_hours, key)
            stale = self._try_stale(key)
            if stale is not None:
                return self._reannotate(stale, symbol, interval)
            raise SourceError(
                "yahoo: rate limited; "
                f"{self._max_retries} retries scheduled in background "
                "(call again in ~30 s)"
            ) from e
        except Exception as e:
            if not _looks_rate_limited(e):
                raise SourceError(f"yahoo: {e}") from e
            self._spawn_bg_retry(symbol, interval, lookback_hours, key)
            stale = self._try_stale(key)
            if stale is not None:
                return self._reannotate(stale, symbol, interval)
            raise SourceError(
                "yahoo: rate limited; "
                f"{self._max_retries} retries scheduled in background "
                "(call again in ~30 s)"
            ) from e

        snap = Snapshot(symbol=symbol.upper(), interval=interval, bars=bars)
        self._stash_last_good(key, snap)
        return snap

    def _spawn_bg_retry(
        self,
        symbol: str,
        interval: str,
        lookback_hours: int,
        key: tuple[str, str, int],
    ) -> None:
        if key in self._in_flight_retries:
            return
        task = asyncio.create_task(
            self._bg_retry(symbol, interval, lookback_hours, key))
        self._in_flight_retries[key] = task

    async def _bg_retry(
        self,
        symbol: str,
        interval: str,
        lookback_hours: int,
        key: tuple[str, str, int],
    ) -> None:
        try:
            for attempt in range(self._max_retries):
                delay = self._backoff_seconds(attempt)
                log.info(
                    "yahoo: bg retry %d/%d for %s in %.1fs",
                    attempt + 1, self._max_retries, key, delay)
                await asyncio.sleep(delay)
                try:
                    bars = await asyncio.wait_for(
                        asyncio.to_thread(
                            self._blocking_fetch, symbol, interval,
                            lookback_hours),
                        timeout=self._fetch_timeout,
                    )
                except asyncio.TimeoutError:
                    log.warning(
                        "yahoo: bg retry timed out for %s", key)
                    return
                except SourceError as e:
                    cause = e.__cause__ or e
                    if not _looks_rate_limited(cause):
                        log.warning(
                            "yahoo: bg retry non-retryable error for %s: %s",
                            key, e)
                        return
                    continue  # rate-limited again
                except Exception as e:
                    if not _looks_rate_limited(e):
                        log.warning(
                            "yahoo: bg retry non-retryable error for %s: %s",
                            key, e)
                        return
                    continue
                snap = Snapshot(symbol=symbol.upper(), interval=interval,
                                bars=bars)
                self._stash_last_good(key, snap)
                log.info(
                    "yahoo: bg retry succeeded for %s on attempt %d",
                    key, attempt + 1)
                return
            log.warning(
                "yahoo: bg retries exhausted for %s after %d attempts",
                key, self._max_retries)
        finally:
            self._in_flight_retries.pop(key, None)

