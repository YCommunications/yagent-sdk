# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Sequential news collector ().

Every ``sweep_interval_secs`` (5 min) the collector sweeps all due sources once,
in config order, one in flight. The interval timer starts with the sweep, so
sweeps begin on a fixed cadence; one that overruns is followed at once by the
next, never overlapped. A feed lists its latest items, so each poll picks up
everything published since the previous one. Each successful response replaces
that source's in-memory snapshot, while only genuinely new items reach the
downstream callback: exact ids are admitted once, and so is each (source,
title) — feeds such as BBC's re-serve an unchanged article under a fresh guid,
and every re-serve used to be archived and sent to the model again. Both are
remembered for the raw-article retention window (the same horizon a restart
reseeds from the archive), and only once the downstream save succeeded. Failures
are recorded as health and backed off; they never terminate or stall the loop
beyond the configured hard timeout.

A feed also lists old items — most-read boxes, live pages, archive links — and
the seen-sets let every one of them in on a fresh archive. So an item is
admitted only by its published date: within the last day for a source never
polled before, then since the source's last successful poll (persisted across
restarts) less a short overlap, and never more than eight hours back after an
outage. An item with no date is never admitted.
"""

from __future__ import annotations

import asyncio
import inspect
import logging
import random
import threading
import time
from dataclasses import dataclass, field
from typing import Any, Awaitable, Callable, Iterable, Optional
from urllib.parse import urlparse

from .sources import (DEFAULT_MAX_BODY_BYTES, CollectableNewsSource, FetchBatch,
                      Headline, HttpNewsSource)

log = logging.getLogger("y_news.collector")

_USER_AGENT = "Y-NewsWatch/1.0 (+local international news monitor)"


@dataclass
class CollectorConfig:
    """Config knobs from """

    inter_source_delay_secs: tuple[float, float] = (1.0, 2.0)
    request_timeout_secs: float = 10.0
    min_source_interval_secs: float = 60.0
    backoff_max_secs: float = 900.0
    # Cadence of full sweeps over every source; 0 = back to back.
    sweep_interval_secs: float = 300.0
    # Admission window — how old a newly listed item may be (by its published
    # date) and still be downloaded. A source never polled before (a new
    # archive, or a source just added) takes the last first_poll_lookback;
    # after that each poll takes what was published since the source's last
    # successful poll, less poll_overlap for items a feed lists late, and
    # never more than max_lookback back (a service that was down for a day
    # catches up on the last 8 hours, not the whole day).
    first_poll_lookback_secs: float = 86400.0
    max_lookback_secs: float = 28800.0
    poll_overlap_secs: float = 3600.0
    # The largest response body a source may send; a bigger one fails that
    # source's poll (streamed, so it is never read whole).
    max_body_bytes: int = DEFAULT_MAX_BODY_BYTES

    def __post_init__(self) -> None:
        low, high = self.inter_source_delay_secs
        low, high = float(low), float(high)
        if low < 0 or high < 0:
            raise ValueError("inter_source_delay_secs cannot be negative")
        if low > high:
            low, high = high, low
        self.inter_source_delay_secs = (low, high)
        self.request_timeout_secs = max(0.01, float(self.request_timeout_secs))
        self.min_source_interval_secs = max(
            0.0, float(self.min_source_interval_secs))
        self.backoff_max_secs = max(0.01, float(self.backoff_max_secs))
        self.sweep_interval_secs = max(0.0, float(self.sweep_interval_secs))
        self.first_poll_lookback_secs = max(
            0.0, float(self.first_poll_lookback_secs))
        self.max_lookback_secs = max(0.0, float(self.max_lookback_secs))
        self.poll_overlap_secs = max(0.0, float(self.poll_overlap_secs))
        try:
            cap = int(self.max_body_bytes)
        except (TypeError, ValueError):
            cap = 0
        if isinstance(self.max_body_bytes, bool) or cap <= 0:
            log.warning("collector.max_body_bytes %r is not a positive integer; "
                        "using %d", self.max_body_bytes, DEFAULT_MAX_BODY_BYTES)
            cap = DEFAULT_MAX_BODY_BYTES
        self.max_body_bytes = cap


@dataclass
class SourceHealth:
    """Live, in-memory health for one configured source."""

    name: str
    kind: str
    url_host: str
    enabled: bool
    status: str = "never"
    ok: Optional[bool] = None
    consecutive_failures: int = 0
    last_attempt: Optional[float] = None
    last_success: Optional[float] = None
    latency_ms: Optional[float] = None
    next_attempt: float = 0.0
    error: Optional[str] = None
    last_item_count: int = 0
    last_new_count: int = 0
    total_new_count: int = 0
    # Re-served items dropped as exact duplicates (same source, same title).
    total_duplicate_count: int = 0
    # Items never downloaded: published before the admission window, or with
    # no published date at all.
    total_stale_count: int = 0
    total_undated_count: int = 0
    not_modified: bool = False


@dataclass
class PollResult:
    """Outcome of polling one source; failures are represented, not raised."""

    source: str
    ok: bool
    headlines: list[Headline] = field(default_factory=list)
    new_headlines: list[Headline] = field(default_factory=list)
    not_modified: bool = False
    error: Optional[str] = None
    # New items left out: published before the admission window / undated.
    skipped_stale: int = 0
    skipped_undated: int = 0


SourceFetcher = Callable[[CollectableNewsSource], Awaitable[FetchBatch]]
ArticleCallback = Callable[[list[Headline]], Any]


class Collector:
    """Poll configured news sources sequentially in round-robin order."""

    def __init__(
        self,
        cfg: CollectorConfig,
        sources: list[CollectableNewsSource],
        *,
        http_client: Any = None,
        fetcher: Optional[SourceFetcher] = None,
        clock: Callable[[], float] = time.time,
        rng: Optional[random.Random] = None,
        on_articles: Optional[ArticleCallback] = None,
        seen_ids: Optional[Iterable[str]] = None,
        seen_titles: Optional[Iterable[tuple[str, Any, float]]] = None,
        seen_ttl_secs: Optional[float] = None,
        last_success: Optional[dict[str, float]] = None,
    ):
        self.cfg = cfg
        self.sources = list(sources)
        self._client = http_client
        self._owns_client = http_client is None
        self._injected_fetcher = fetcher
        self._fetch: SourceFetcher = fetcher or self._fetch_source
        self._clock = clock
        self._rng = rng or random.Random()
        self._on_articles = on_articles
        self._cursor = 0
        self._stop = asyncio.Event()
        # What has been admitted downstream, and when. Seeded from the
        # store on startup so a restart does not recount (or re-forward)
        # already-archived articles as new. Entries older than
        # ``seen_ttl_secs`` are pruned every sweep (None keeps them forever):
        # main passes the raw-article retention it also seeds from, so a
        # long-running process forgets exactly what a restart would not have
        # reloaded — and neither set grows without bound.
        self._seen_ttl = (max(0.0, float(seen_ttl_secs))
                          if seen_ttl_secs is not None else None)
        seeded_at = self._clock()
        # Archived ids. The store's INSERT OR IGNORE dedups ids on its own, so
        # this is only a cache and startup time is a good enough stamp.
        self._seen_ids: dict[str, float] = dict.fromkeys(seen_ids or (),
                                                         seeded_at)
        # (source, normalized title) of every archived item, stamped with its
        # fetch time: the exact-news key that survives a feed's guid/url churn.
        # Nothing else enforces it, so its horizon must match the archive's.
        self._seen_keys: dict[tuple[str, str], float] = {}
        for name, title, fetched in seen_titles or ():
            key = _content_key(name, title)
            if key is not None:
                self._seen_keys[key] = float(fetched)
        self._health_lock = threading.RLock()
        self._health: dict[str, SourceHealth] = {}
        # Each source's last successful poll as persisted before a restart:
        # where its admission window resumes (see CollectorConfig). Kept in
        # the health it is persisted from, so it survives restarts that come
        # before the source is polled again.
        last_success = last_success or {}
        for source in self.sources:
            if isinstance(source, HttpNewsSource):
                source.max_body_bytes = cfg.max_body_bytes
            host = urlparse(source.spec.url).hostname or ""
            last = last_success.get(source.name)
            self._health[source.name] = SourceHealth(
                name=source.name,
                kind=source.spec.kind,
                url_host=host,
                enabled=source.spec.enabled,
                status="never" if source.spec.enabled else "disabled",
                last_success=float(last) if last is not None else None,
            )

    # -- lifecycle -------------------------------------------------------
    async def open(self) -> "Collector":
        if self._client is None and self._injected_fetcher is None and self.sources:
            import httpx  # lazy: tests with injected fetchers do not need it
            self._client = httpx.AsyncClient(
                follow_redirects=True,
                headers={"User-Agent": _USER_AGENT},
                timeout=self.cfg.request_timeout_secs,
                limits=httpx.Limits(max_connections=4, max_keepalive_connections=2),
            )
        return self

    async def aclose(self) -> None:
        if self._client is not None and self._owns_client:
            await self._client.aclose()
            self._client = None

    async def __aenter__(self) -> "Collector":
        return await self.open()

    async def __aexit__(self, *exc: Any) -> None:
        await self.aclose()

    def stop(self) -> None:
        self._stop.set()

    # -- health ----------------------------------------------------------
    def source_health(self) -> list[dict[str, Any]]:
        """Return a JSON-ready health snapshot in config order."""

        now = self._clock()
        out: list[dict[str, Any]] = []
        with self._health_lock:
            for source in self.sources:
                state = self._health[source.name]
                out.append({
                    "name": state.name,
                    "kind": state.kind,
                    "host": state.url_host,
                    "enabled": state.enabled,
                    "status": state.status,
                    "ok": state.ok,
                    "backing_off": bool(
                        state.enabled and state.ok is False and
                        now < state.next_attempt),
                    "consecutive_failures": state.consecutive_failures,
                    "last_attempt": _whole_or_none(state.last_attempt),
                    "last_success": _whole_or_none(state.last_success),
                    "latency_ms": (round(state.latency_ms, 1)
                                   if state.latency_ms is not None else None),
                    "next_attempt": (_whole_or_none(state.next_attempt)
                                     if state.next_attempt > now else None),
                    "error": state.error,
                    "last_item_count": state.last_item_count,
                    "last_new_count": state.last_new_count,
                    "total_new_count": state.total_new_count,
                    "total_duplicate_count": state.total_duplicate_count,
                    "total_stale_count": state.total_stale_count,
                    "total_undated_count": state.total_undated_count,
                    "not_modified": state.not_modified,
                })
        return out

    # -- one source ------------------------------------------------------
    async def _fetch_source(self, source: CollectableNewsSource) -> FetchBatch:
        return await source.fetch(
            self._client, timeout=self.cfg.request_timeout_secs)

    def _interval_for(self, source: CollectableNewsSource) -> float:
        configured = source.spec.min_interval_secs
        return max(0.0, float(configured)) if configured is not None else \
            self.cfg.min_source_interval_secs

    def _next_ready_source(self) -> Optional[CollectableNewsSource]:
        if not self.sources:
            return None
        now = self._clock()
        with self._health_lock:
            for _ in range(len(self.sources)):
                source = self.sources[self._cursor]
                self._cursor = (self._cursor + 1) % len(self.sources)
                state = self._health[source.name]
                if state.enabled and now >= state.next_attempt:
                    return source
        return None

    def _seconds_until_ready(self) -> float:
        now = self._clock()
        with self._health_lock:
            waits = [max(0.0, state.next_attempt - now)
                     for state in self._health.values() if state.enabled]
        return min(waits) if waits else 1.0

    async def tick(self) -> Optional[PollResult]:
        """Poll the next ready source, or return ``None`` when all must wait."""

        source = self._next_ready_source()
        if source is None:
            return None
        return await self._poll(source)

    async def _poll(self, source: CollectableNewsSource) -> PollResult:
        """Fetch one source, admit its new items downstream, record health."""

        started = self._clock()
        with self._health_lock:
            self._health[source.name].last_attempt = started
        try:
            batch = await asyncio.wait_for(
                self._fetch(source), timeout=self.cfg.request_timeout_secs)
            if isinstance(batch, list):  # friendly injection seam for fixtures
                batch = FetchBatch(batch, raw_count=len(batch))
            if not isinstance(batch, FetchBatch):
                raise TypeError("source fetcher must return FetchBatch")
        except asyncio.CancelledError:
            raise
        except asyncio.TimeoutError:
            return self._record_failure(source, started, "timeout")
        except Exception as exc:  # a bad source is a signal, not a loop failure
            error = f"{type(exc).__name__}: {exc}"[:300]
            return self._record_failure(source, started, error)

        finished = self._clock()
        if not batch.not_modified:
            source.set_headlines(batch.headlines)

        since = self._admit_since(source, finished)
        new: list[Headline] = []
        new_keys: dict[tuple[str, str], None] = {}  # this batch's, ordered
        duplicates = stale = undated = 0
        for item in batch.headlines:
            item_id = str(item.get("id") or "")
            if not item_id or item_id in self._seen_ids:
                continue
            # Only news this poll has not had yet, by its published date: a
            # feed also lists items days or years old (most-read boxes, live
            # pages, archive links), and the seen-sets alone let every one of
            # them in on a fresh archive or after they aged out. An item with
            # no date cannot be placed in time at all, so it never comes in.
            # Neither is admitted, so its id is remembered at once — like a
            # duplicate's — or it would be weighed again on every poll.
            published = item.get("published")
            if published is None:
                self._seen_ids[item_id] = finished
                undated += 1
                continue
            # A date without a time of day may be any hour of that day.
            latest = float(published) + (
                86400.0 if item.get("published_date_only") else 0.0)
            if latest < since:
                self._seen_ids[item_id] = finished
                stale += 1
                continue
            # Exact news, checked before it is stored or sent to the model: a
            # source re-serving an item it already carried under a new guid or
            # url. A changed title under the same url is an UPDATE (a storm
            # upgraded, a toll revised) and passes; the same title from
            # another outlet is corroboration and passes too.
            key = _content_key(source.name, item.get("title"))
            if key is not None:
                if key in self._seen_keys or key in new_keys:
                    # Never admitted, so nothing downstream depends on it:
                    # remember the id now or it recounts on every poll.
                    self._seen_ids[item_id] = finished
                    duplicates += 1
                    continue
                new_keys[key] = None
            new.append(item)

        with self._health_lock:
            state = self._health[source.name]
            state.status = "not_modified" if batch.not_modified else "ok"
            state.ok = True
            state.consecutive_failures = 0
            state.last_success = finished
            state.latency_ms = max(0.0, finished - started) * 1000.0
            state.next_attempt = finished + self._interval_for(source)
            state.error = None
            state.last_item_count = len(batch.headlines)
            state.last_new_count = len(new)
            state.total_new_count += len(new)
            state.total_duplicate_count += duplicates
            state.total_stale_count += stale
            state.total_undated_count += undated
            state.not_modified = batch.not_modified

        admitted = True
        if new and self._on_articles is not None:
            try:
                result = self._on_articles(new)
                if inspect.isawaitable(result):
                    await result
            except asyncio.CancelledError:
                raise
            except Exception:  # downstream summary queue must not stop collection
                admitted = False
                log.exception("source %s downstream article callback failed; "
                              "its %d new item(s) stay unseen and are retried "
                              "on the next poll", source.name, len(new))
        # Seen only once the archive has them: marking them before the save
        # lost every item of a batch whose write failed, for good.
        if admitted:
            for item in new:
                self._seen_ids[str(item["id"])] = finished
            self._seen_keys.update(dict.fromkeys(new_keys, finished))

        log.debug("source %s: %s, %d item(s), %d new, %d duplicate, "
                  "%d older than the window, %d undated",
                  source.name, state.status, len(batch.headlines), len(new),
                  duplicates, stale, undated)
        return PollResult(
            source=source.name,
            ok=True,
            headlines=list(batch.headlines),
            new_headlines=new,
            not_modified=batch.not_modified,
            skipped_stale=stale,
            skipped_undated=undated,
        )

    def _admit_since(self, source: CollectableNewsSource,
                     now: float) -> float:
        """The oldest published time a poll of ``source`` at ``now`` admits:
        the last day for a source never polled, else its last successful poll
        less the overlap, capped at ``max_lookback_secs`` (CollectorConfig)."""
        with self._health_lock:
            last = self._health[source.name].last_success
        if last is None:
            return now - self.cfg.first_poll_lookback_secs
        # A persisted time from a clock that ran ahead must not shut out now.
        return max(min(last, now) - self.cfg.poll_overlap_secs,
                   now - self.cfg.max_lookback_secs)

    def _record_failure(self, source: CollectableNewsSource, started: float,
                        error: str) -> PollResult:
        finished = self._clock()
        with self._health_lock:
            state = self._health[source.name]
            state.status = "backoff"
            state.ok = False
            state.consecutive_failures += 1
            state.latency_ms = max(0.0, finished - started) * 1000.0
            base = max(1.0, self._interval_for(source))
            backoff = min(self.cfg.backoff_max_secs,
                          base * (2 ** (state.consecutive_failures - 1)))
            state.next_attempt = finished + backoff
            state.error = error
            state.last_item_count = 0
            state.last_new_count = 0
            state.not_modified = False
        log.warning("source %s failed; retry in %.1fs: %s",
                    source.name, backoff, error)
        return PollResult(source=source.name, ok=False, error=error)

    # -- sweeps ------------------------------------------------------------
    def _due_in_sweep(self, source: CollectableNewsSource) -> bool:
        """Enabled, and its interval or failure back-off is over — give or take
        half a sweep, so one ending a few seconds into the next sweep is taken
        on it instead of being skipped for a whole interval by jitter."""
        slack = self.cfg.sweep_interval_secs / 2.0
        with self._health_lock:
            state = self._health[source.name]
            return state.enabled and \
                self._clock() + slack >= state.next_attempt

    async def _sleep_or_stop(self, delay: float) -> bool:
        """Sleep ``delay`` seconds unless stopped first; True when stopped."""
        try:
            await asyncio.wait_for(self._stop.wait(), timeout=delay)
        except asyncio.TimeoutError:
            return False
        return True

    def _prune_seen(self) -> None:
        """Forget admissions older than ``seen_ttl_secs`` (see __init__)."""
        if self._seen_ttl is None:
            return
        cutoff = self._clock() - self._seen_ttl
        self._seen_ids = {k: t for k, t in self._seen_ids.items()
                          if t >= cutoff}
        self._seen_keys = {k: t for k, t in self._seen_keys.items()
                           if t >= cutoff}

    async def sweep(self) -> list[PollResult]:
        """Poll every due source once, in config order, one at a time."""

        self._prune_seen()
        results: list[PollResult] = []
        for source in self.sources:
            if self._stop.is_set() or not self._due_in_sweep(source):
                continue
            if results:
                low, high = self.cfg.inter_source_delay_secs
                if await self._sleep_or_stop(self._rng.uniform(low, high)):
                    break
            results.append(await self._poll(source))
        return results

    # -- continuous loop -------------------------------------------------
    async def run(self) -> None:
        """Sweep every ``sweep_interval_secs`` until :meth:`stop`.

        The timer starts together with the sweep, so a sweep's own duration
        does not push the cadence back; one that outlasts the interval is
        followed at once by the next, never run alongside it."""

        self._stop.clear()
        interval = self.cfg.sweep_interval_secs
        while not self._stop.is_set():
            started = time.monotonic()
            try:
                results = await self.sweep()
            except asyncio.CancelledError:
                raise
            except Exception:  # belt-and-suspenders: a sweep bug cannot kill collection
                log.exception("collector sweep failed")
                results = []
            elapsed = time.monotonic() - started
            if results:
                log.info("collector sweep: %d source(s) in %.0fs, %d ok, "
                         "%d new, %d too old, %d undated", len(results),
                         elapsed, sum(1 for r in results if r.ok),
                         sum(len(r.new_headlines) for r in results),
                         sum(r.skipped_stale for r in results),
                         sum(r.skipped_undated for r in results))
            delay = interval - elapsed
            if interval > 0 and delay <= 0:
                log.warning("collector sweep took %.0fs, over the %.0fs "
                            "interval; starting the next one now",
                            elapsed, interval)
            if not results:
                # Nothing was due (all disabled or backing off): never spin.
                delay = max(delay, 0.01,
                            min(self._seconds_until_ready(), interval or 1.0))
            if delay > 0:
                await self._sleep_or_stop(delay)
            else:
                await asyncio.sleep(0)


def _whole_or_none(value: Optional[float]) -> Optional[int]:
    return int(value) if value is not None else None


def _content_key(source: str, title: Any) -> Optional[tuple[str, str]]:
    """The exact-news key: source plus case- and whitespace-folded title, or
    None for an untitled item (never deduplicated — nothing to compare)."""
    norm = " ".join(str(title or "").split()).casefold()
    return (str(source), norm) if norm else None


__all__ = [
    "Collector", "CollectorConfig", "PollResult", "SourceHealth",
]
