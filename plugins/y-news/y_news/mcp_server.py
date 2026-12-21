# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""ynews — the MCP server for the international news collector.

This is the only interface the Analyst sees. Every tool returns **structured
JSON** (never prose) — the LLM narrates on top, but ynews owns the data.

Two layers:

* :class:`NewsMcpService` — plain, dict-returning methods (one per tool). All
  the logic lives here so it is unit-testable without any MCP/HTTP machinery.
* :func:`build_server` — wraps those methods as FastMCP tools (typed input
  schemas from the signatures, ``structured_output`` so the dict comes back as
  structured content). :func:`serve` runs it over Streamable HTTP.

The three tools below remain the skeleton's stable surface. Source adapters
now populate each source's in-memory latest snapshot continuously; later
milestones replace those snapshots with the SQLite archive and LLM pipeline.

    class ReutersWorld(NewsSource):
        name = "reuters-world"
        def headlines(self, *, topic=None, region=None, language="en",
                      limit=20):
            ...  # fetch + normalize to Headline dicts
            return [...]

    svc = NewsMcpService()
    svc.add_source(ReutersWorld())

``news_status`` includes live collector health. ``news_headlines`` reads only
the cached latest snapshots, so an MCP query never performs network I/O.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import time
from typing import Any, Callable, Optional

from . import budget
from .sources import Headline, NewsSource, format_news_time

_ALERT_POLL_SECS = 0.5
_WAIT_TIMEOUT_MIN = 1
_WAIT_TIMEOUT_MAX = 60
_ALERT_QUEUE_MAX = 1000

log = logging.getLogger("y_news")


# A normalized headline. Documented here as the contract every NewsSource
# returns and every tool consumer reads; kept as a plain dict (not a dataclass)
# so it serializes straight through FastMCP's structured output.
#
#   Headline = {
#       "id":        str,           # stable per (source, article)
#       "title":     str,
#       "url":       str,
#       "source":    str,           # NewsSource.name
#       "region":    str | None,    # ISO country / region code, if known
#       "language":  str,           # ISO 639-1
#       "published": int | None,    # unix seconds
#       "published_date_only": bool, # the feed gave a date, no time of day
#       "summary":   str | None,
#   }
#
# Served rows add "published_at": str | None — the date and time as people read
# it ("2026-11-18 06:05 PST", or "2026-11-18" for a date-only item).
# A pending alert (breaking-news item) awaiting narration, in the shape the
# llm_bridge per-server alert pump consumes — see news_wait_alert.
#
#   NewsAlert = {
#       "id":       str,
#       "severity": str,            # "info" | "warning" | "critical"
#       "summary":  str,            # the human line the Analyst narrates from
#       "headline": Headline | None,
#       "article":  dict | None,    # citable {title, source, url, published,
#                                   # published_at} — the pump appends it to
#                                   # the alert verbatim, date and time included
#       "url":      str | None,
#       "ts":       int,
#   }
NewsAlert = dict[str, Any]

_SEVERITY_ORDER = {"info": 0, "warning": 1, "critical": 2}

# Last-line, exact-duplicate suppression at the delivery chokepoint. The alert
# matcher already dedupes near-duplicate *stories* (alerts.fingerprint_duplicate),
# but clustering can split one event into two story_ids whose entity fingerprints
# differ enough to slip that check while their user-visible headline is byte
# identical — so the same alert is narrated twice. push_alert therefore drops an
# alert whose (delivery target, normalized headline) was already enqueued within
# this window. It is deliberately short (« alerts.cooldown_secs, 1800s) so a
# legitimate escalation re-page of the same story — which is always at least a
# cooldown apart — is never suppressed; only same-batch echoes are.
_HEADLINE_DEDUP_WINDOW_SECS = 300

# Returned in `note` when a topic filter yields zero rows. Small local models
# reliably act on hints inside the tool RESULT where system-prompt rules alone
# get ignored, so this is load-bearing for the /ynews UX, not cosmetic.
_EMPTY_TOPIC_NOTE = (
    "No stored headlines matched every word of this topic. Retry with ONE "
    "shorter keyword (e.g. 'iran' instead of 'US Iran war'), or use "
    "news_search, which ranks by relevance."
)

# Returned in `note` when the served rows include non-English sources. Same
# reasoning as _EMPTY_TOPIC_NOTE: a rule carried in the tool RESULT lands where
# a system-prompt rule alone gets dropped by a small model, and an untranslated
# German/French summary reaching the user is the exact failure this prevents.
_TRANSLATE_NOTE = (
    "Some rows are not in English. Always write the SUMMARY you give the user "
    "in English: use each row's headline_en when present, otherwise translate "
    "its title/summary yourself. You may keep the original-language title and "
    "source name alongside your English summary."
)


def _has_foreign_rows(rows: Any) -> bool:
    """True when any served headline declares a non-English source language.

    Reads the row's declared ISO ``language`` rather than sniffing the text:
    the feed catalog sets it, so it is exact, and an item with no declared
    language stays out of the way."""
    for row in rows or ():
        lang = str((row or {}).get("language") or "").strip().lower()
        if lang and not lang.startswith("en"):
            return True
    return False


class NewsMcpService:
    """All ynews tool logic. Holds registered sources; returns plain dicts.

    With no configured sources the original well-formed empty payloads remain.
    With live sources, pull tools read the collector-maintained snapshots.
    """

    def __init__(self, *, sources: Optional[list[NewsSource]] = None,
                 clock=time.time,
                 health_provider: Optional[
                     Callable[[], list[dict[str, Any]]]] = None,
                 store: Optional[Any] = None,
                 pipeline_stats: Optional[
                     Callable[[], dict[str, Any]]] = None,
                 sampler: Optional[Any] = None,
                 breaking_scope: str = "off",
                 alert_max_age_secs: Optional[int] = None):
        self._sources: list[NewsSource] = list(sources or [])
        # How long an alert stays deliverable (alerts.max_age_secs); older
        # ones are never handed to the pump. None = no limit.
        self._alert_max_age = (int(alert_max_age_secs)
                               if alert_max_age_secs is not None else None)
        # Who a breaking broadcast may reach, out of the recipient list the
        # pump polls with: "watchers" (the sessions holding a live watch) or
        # "all". See Store.lease_alerts / store._broadcast_audience.
        self._breaking_scope = str(breaking_scope or "off").lower()
        self._clock = clock
        self._health_provider = health_provider
        # The shared Sampler (SessionSampler). news_watch no longer needs it —
        # a subject is stored verbatim and the summarizer scores stories against
        # it — but news_status still reports its health.
        self._sampler = sampler
        # when a Store is wired in, news_headlines serves the restart-safe
        # SQLite archive instead of the in-memory latest snapshots. The store
        # must be opened thread_local=True — these methods run on the MCP
        # server's worker threads and each needs its own reader connection.
        self._store = store
        # the currently-connected sampling-capable bridge ServerSession.
        # Alert-pump clients intentionally do not advertise sampling and must
        # never displace this channel.
        self._live_session: Optional[Any] = None
        self._pipeline_stats = pipeline_stats
        # Without a Store (SDK unit/embedded use) retain the bounded in-memory
        # queue. Production uses Store.alert_outbox for restart-safe delivery.
        self._alerts: list[NewsAlert] = []
        self._alert_seq = 0
        # (target, normalized-headline) -> ts of the last alert delivered for it,
        # the exact-duplicate suppressor in push_alert. Runs on the single event
        # loop (push_alert asserts loop affinity), so a plain dict needs no lock.
        self._recent_alert_keys: dict[tuple[Optional[str], str], int] = {}
        self._alert_lock = asyncio.Lock()
        # Set by push_alert so a waiting news_wait_alert returns at once
        # instead of sitting out its poll interval. Loop-agnostic until first
        # awaited (3.10+), so constructing it off-loop here is safe.
        self._alert_signal = asyncio.Event()
        try:
            self._loop: Optional[asyncio.AbstractEventLoop] = \
                asyncio.get_running_loop()
        except RuntimeError:
            self._loop = None

    # -- source registry (the extension point) ----------------------------
    def add_source(self, source: NewsSource) -> None:
        """Register a news source. Idempotent on ``source.name``."""
        if any(s.name == source.name for s in self._sources):
            log.warning("news source %r already registered; ignoring", source.name)
            return
        self._sources.append(source)
        log.info("registered news source %r", source.name)

    @property
    def source_names(self) -> list[str]:
        return [s.name for s in self._sources]

    # -- live sampling session ---------------------------------------
    def note_session(self, session: Any) -> None:
        """Record the bridge session behind the current tool call as the live
        sampling channel, but only when it advertised MCP sampling."""
        if self._session_can_sample(session):
            self._live_session = session

    @staticmethod
    def _session_can_sample(session: Any) -> bool:
        if session is None:
            return False
        check = getattr(session, "check_client_capability", None)
        if check is None:
            return True  # non-standard embedders/tests are assumed capable
        try:
            from mcp import types
            return bool(check(types.ClientCapabilities(
                sampling=types.SamplingCapability())))
        except Exception:
            return False

    def clear_session(self, session: Any = None) -> None:
        """Invalidate a failed sampling channel without clearing a newer one."""
        if session is None or session is self._live_session:
            self._live_session = None

    def current_session(self) -> Optional[Any]:
        """The live bridge session for :class:`SessionSampler`, or None."""
        return self._live_session

    def attach_sampler(self, sampler: Any) -> None:
        """Wire the shared Sampler in after construction (main builds it from
        :meth:`current_session`, so the service must exist first)."""
        self._sampler = sampler

    def push_alert(self, alert: NewsAlert) -> None:
        """Enqueue a breaking-news alert for news_wait_alert to deliver.

        The collector and MCP server share one asyncio loop. If this
        service has already bound to a loop, cross-thread/cross-loop writes are
        rejected instead of racing. The queue is bounded while alerts are pending.
        """
        self._assert_loop_affinity()
        severity = str(alert.get("severity") or "info").lower()
        if severity not in _SEVERITY_ORDER:
            raise ValueError(
                "alert severity must be one of: info, warning, critical")
        alert = {**alert, "severity": severity,
                 "ts": alert.get("ts", int(self._clock()))}
        if self._is_duplicate_headline(alert):
            log.info("alert suppressed as exact-duplicate headline: %s",
                     alert.get("id"))
            return
        if self._store is not None:
            self._store.enqueue_alert(alert, now=int(self._clock()))
        else:
            self._alert_seq += 1
            alert["_seq"] = self._alert_seq
            self._alerts.append(alert)
            if len(self._alerts) > _ALERT_QUEUE_MAX:
                del self._alerts[:-_ALERT_QUEUE_MAX]
        # Wake any long-poll parked in _wait_for_alert. Same loop (affinity is
        # asserted above), so no thread-safe hand-off is needed.
        self._alert_signal.set()

    def _is_duplicate_headline(self, alert: NewsAlert) -> bool:
        """True if an alert with the same delivery target + headline was already
        delivered within ``_HEADLINE_DEDUP_WINDOW_SECS`` — the exact-duplicate
        chokepoint. Records the key (and prunes the window) as a side effect when
        it decides to let the alert through, so a first-of-its-kind alert always
        passes and only a byte-identical repeat is dropped.

        The target is folded exactly as :meth:`Store.enqueue_alert` folds it
        (``"global"``/empty → broadcast) so a breaking ``global`` alert and a
        per-session subject match for the same headline stay distinct, as they
        do today. An alert with no headline text is never suppressed."""
        headline = str(alert.get("headline") or alert.get("summary") or "")
        norm = " ".join(headline.split()).casefold()
        if not norm:
            return False
        target = str(alert.get("session_id") or "").strip() or None
        if target == "global":
            target = None
        key = (target, norm)
        now = int(alert.get("ts") or self._clock())
        cutoff = now - _HEADLINE_DEDUP_WINDOW_SECS
        # Prune expired keys so the cache stays bounded by the (short) window.
        self._recent_alert_keys = {
            k: ts for k, ts in self._recent_alert_keys.items() if ts >= cutoff}
        last = self._recent_alert_keys.get(key)
        if last is not None and last >= cutoff:
            return True
        self._recent_alert_keys[key] = now
        return False

    def _assert_loop_affinity(self) -> None:
        try:
            running = asyncio.get_running_loop()
        except RuntimeError:
            if self._loop is not None:
                raise RuntimeError("push_alert must run on the y-news event loop")
            return
        if self._loop is None:
            self._loop = running
        elif running is not self._loop:
            raise RuntimeError("push_alert called from a different event loop")

    # -- news_status ------------------------------------------------------
    def news_status(self) -> dict[str, Any]:
        """Service liveness + registered-source inventory.

        In the skeleton ``sources`` is 0 and ``up`` is still True — the server
        is running and reachable, it simply has nothing wired in yet.
        """
        health = self._health_provider() if self._health_provider else []
        healthy = sum(1 for item in health if item.get("ok") is True)
        failing = sum(1 for item in health if item.get("ok") is False)
        store_stats: Optional[dict[str, Any]] = None
        # Alert delivery backlog. In production (store-backed) alerts live in the
        # durable outbox, drained by the llm_bridge pump — self._alerts is empty,
        # so it would always read 0 and hide a real backlog. Report the outbox's
        # own view instead; the in-memory list is only the embedded-SDK fallback.
        backlog: Optional[dict[str, Any]] = None
        if self._store is not None:
            try:
                store_stats = self._store.stats()
            except Exception as exc:  # status must stay serviceable
                log.warning("store stats failed: %s", exc)
                store_stats = {"error": str(exc)}
            try:
                backlog = self._store.alert_backlog(
                    now=int(self._clock()), max_age_secs=self._alert_max_age)
            except Exception as exc:  # backlog must never sink status
                log.warning("alert backlog read failed: %s", exc)
                backlog = {"error": str(exc)}
        else:
            backlog = {"total": len(self._alerts),
                       "undelivered": len(self._alerts)}
        pending = (backlog.get("undelivered")
                   if isinstance(backlog, dict)
                   and isinstance(backlog.get("undelivered"), int)
                   else len(self._alerts))
        # `sampling_live` is the CHANNEL (a sampling-capable bridge session is
        # bound); `sampling` is what that channel can actually do right now —
        # the model behind the bridge can be down while the session is fine,
        # and that is precisely when summaries stop.
        sampling: Optional[dict[str, Any]] = None
        status_fn = getattr(self._sampler, "status", None)
        if callable(status_fn):
            try:
                sampling = status_fn()
            except Exception as exc:  # status must stay serviceable
                log.warning("sampler status failed: %s", exc)
                sampling = {"error": str(exc)}
        return {
            "store": store_stats,
            "pipeline": (self._pipeline_stats()
                         if self._pipeline_stats else None),
            "sampling_live": self._session_can_sample(self._live_session),
            "sampling": sampling,
            "service": "ynews",
            "up": True,
            "skeleton": len(self._sources) == 0,
            "sources": len(self._sources),
            "source_names": self.source_names,
            "sources_healthy": healthy,
            "sources_failing": failing,
            "source_health": health,
            # Not-yet-delivered alerts (see alert_backlog for total/oldest).
            "pending_alerts": pending,
            "alert_backlog": backlog,
            "ts": int(self._clock()),
        }

    # -- news_headlines ---------------------------------------------------
    def news_headlines(self, topic: Optional[str] = None,
                       region: Optional[str] = None, language: str = "en",
                       limit: int = 20) -> dict[str, Any]:
        """Merged headlines across sources matching the filters.

        No sources → an empty ``headlines`` list (never fabricated news).
        With a store this reads the SQLite archive (restart-safe, spans
        every source ever collected); without one it falls back to the
        in-memory latest snapshots. A store read failure also falls back —
        stale headlines beat none.
        """
        limit = max(1, min(int(limit), 100))
        merged: list[Headline] = []
        errors: list[dict[str, str]] = []
        queried = [src for src in self._sources
                   if bool(getattr(src, "enabled", True))]
        if self._store is not None:
            try:
                rows = self._store.query_headlines(
                    topic=topic, region=region, language=language, limit=limit)
                out = {
                    "topic": topic, "region": region, "language": language,
                    "limit": limit, "count": len(rows), "headlines": rows,
                    "archive": True,
                    "sources_queried": [source.name for source in queried],
                    "errors": errors,
                }
                if not rows and topic:
                    # Actionable hint for the calling model: a zero-hit topic
                    # is almost always over-specified, not "no news".
                    out["note"] = _EMPTY_TOPIC_NOTE
                elif _has_foreign_rows(rows):
                    out["note"] = _TRANSLATE_NOTE
                return out
            except Exception as exc:
                log.exception("archive read failed; serving snapshots")
                errors.append({"source": "store", "error": str(exc)})
        for src in queried:
            try:
                merged.extend(src.headlines(topic=topic, region=region,
                                            language=language, limit=limit))
            except Exception as exc:  # a bad source must not sink the tool
                log.warning("source %r failed: %s", src.name, exc)
                errors.append({"source": src.name, "error": str(exc)})
        # Newest first when a published time is present; cap to `limit`.
        merged.sort(key=lambda h: h.get("published") or 0, reverse=True)
        merged = [{**h, "published_at": format_news_time(
            h.get("published"), h.get("published_date_only"))}
            for h in merged[:limit]]
        out = {
            "topic": topic, "region": region, "language": language,
            "limit": limit, "count": len(merged[:limit]),
            "headlines": merged[:limit],
            "sources_queried": [source.name for source in queried],
            "errors": errors,
        }
        if not merged and topic:
            out["note"] = _EMPTY_TOPIC_NOTE
        elif _has_foreign_rows(out["headlines"]):
            out["note"] = _TRANSLATE_NOTE
        return out

    # -- news_wait_alert (long-poll) --------------------------------------
    async def news_wait_alert(
            self, timeout: int = 30, severity_min: Optional[str] = None,
            consumer_id: Optional[str] = None,
            session_ids: Optional[list[str]] = None,
            limit: int = 100) -> dict[str, Any]:
        """Long-poll: block until the next breaking-news alert or the deadline.

        Drains queued alerts at/above ``severity_min``, waiting for one to
        arrive when none is pending. The return shape
        (``timed_out``/``count``/``findings``) is the one the llm_bridge
        per-server alert pump reads. The alert matcher supplies story alerts;
        until then this normally times out.

        ``session_ids`` is the pump's recipient list and doubles as the routing
        audience: each finding comes back with the ``recipient_session_ids``
        that should actually receive it (a watch alert its owner; a breaking
        broadcast the polled sessions that subscribe to news, minus anyone who
        already had that story as a subject match), and a finding nobody is left
        for is acked as suppressed instead of returned. See
        :meth:`Store.lease_alerts`.
        """
        timeout = max(_WAIT_TIMEOUT_MIN, min(int(timeout), _WAIT_TIMEOUT_MAX))
        if severity_min is not None and severity_min not in _SEVERITY_ORDER:
            raise ValueError(
                "severity_min must be one of: info, warning, critical")
        floor = _SEVERITY_ORDER.get(severity_min or "info", 0)
        self._assert_loop_affinity()
        deadline = self._clock() + timeout
        # Bounded by REAL elapsed time as well as the injected clock: `_clock`
        # supplies content timestamps and a caller may freeze it, but a poll
        # must never outlive its own timeout — a frozen clock with an empty
        # queue otherwise loops forever.
        wall_deadline = time.monotonic() + timeout
        while self._clock() < deadline and time.monotonic() < wall_deadline:
            # Arm BEFORE reading the queue: an alert enqueued while the lease
            # below is in flight then leaves the signal set, so the wait at the
            # bottom returns immediately rather than missing the push and
            # costing a full poll interval.
            self._alert_signal.clear()
            if self._store is not None:
                consumer = str(consumer_id or "legacy")
                # Off-loop: lease_alerts opens a write transaction, and this
                # tool is the one MCP entry point that is NOT wrapped in
                # asyncio.to_thread by build_server (it has to stay async to
                # long-poll). Running it inline parked the event loop — and
                # therefore the collector and every other MCP request — on a
                # blocking SQLite write for up to busy_timeout.
                matching = await asyncio.to_thread(
                    lambda: self._store.lease_alerts(
                        consumer_id=consumer,
                        severity_min=severity_min or "info",
                        # Legacy callers cannot enumerate targeted watch
                        # alerts; without a logical consumer they see
                        # broadcasts only.
                        session_ids=(session_ids if consumer_id is not None
                                     else []),
                        # Doubles as the routing audience: each finding comes
                        # back with the recipients that should actually get it
                        # (targeted → its owner; breaking → the polled sessions
                        # that subscribe to news, minus anyone who already had
                        # this story as a subject match).
                        recipients=session_ids,
                        breaking_scope=self._breaking_scope,
                        max_age_secs=self._alert_max_age,
                        limit=limit, now=int(self._clock())))
                # Old callers have no ack tool. Preserve their historic
                # drain-on-read contract while configured pumps use leases.
                if matching and consumer_id is None:
                    await asyncio.to_thread(
                        self._store.ack_alerts,
                        consumer_id=consumer,
                        alert_ids=[a["alert_id"] for a in matching],
                        now=int(self._clock()))
                if matching:
                    return {"timed_out": False, "count": len(matching),
                            "findings": matching}
                await self._wait_for_alert(deadline)
                continue
            async with self._alert_lock:
                if self._alert_max_age is not None:
                    oldest = int(self._clock()) - self._alert_max_age
                    self._alerts = [a for a in self._alerts
                                    if int(a.get("ts") or 0) >= oldest]
                matching = [a for a in self._alerts
                            if _SEVERITY_ORDER.get(
                                a.get("severity", "info"), 0) >= floor]
                if matching:
                    delivered = {a["_seq"] for a in matching}
                    self._alerts = [a for a in self._alerts
                                    if a["_seq"] not in delivered]
            if matching:
                return {
                    "timed_out": False, "count": len(matching),
                    # Keyed "findings" for pump compatibility; each is a
                    # narratable alert with a `summary` line.
                    "findings": [{k: v for k, v in a.items()
                                  if not k.startswith("_")} for a in matching],
                }
            await self._wait_for_alert(deadline)
        return {"timed_out": True, "count": 0, "findings": []}

    async def _wait_for_alert(self, deadline: float) -> None:
        """Park until push_alert signals, `_ALERT_POLL_SECS` passes, or the
        caller's deadline arrives — whichever is first.

        The signal covers the common path and makes a pushed alert's delivery
        immediate. The interval is a backstop that must stay: alerts also
        reach the outbox without going through push_alert (the forecast watch
        writes to it directly, see forecast/watch.py), and an unacked lease
        becomes eligible again purely with the passage of time. Neither has
        anything to set an event with.
        """
        timeout = min(_ALERT_POLL_SECS, deadline - self._clock())
        if timeout <= 0:
            return
        try:
            await asyncio.wait_for(self._alert_signal.wait(), timeout)
        except asyncio.TimeoutError:
            pass

    def news_ack_alert(self, consumer_id: str,
                       alert_ids: list[str]) -> dict[str, Any]:
        """Acknowledge leased findings after downstream delivery succeeds."""
        if self._store is None:
            return {"acked": 0}
        acked = self._store.ack_alerts(
            consumer_id=consumer_id, alert_ids=alert_ids,
            now=int(self._clock()))
        return {"acked": acked}

    # -- news_watch (subject subscriptions) -------------------------------
    async def news_watch(self, action: str, subject: Optional[str] = None,
                         severity_min: Optional[str] = None,
                         expires: Optional[int] = None,
                         watch_id: Optional[str] = None,
                         session_id: Optional[str] = None,
                         mode: Optional[str] = None,
                         probability_min: Optional[float] = None,
                         probability_delta_min: Optional[float] = None,
                         relevance_min: Optional[float] = None
                         ) -> dict[str, Any]:
        """Manage this Y session's subject alerts.

        ``action`` is ``add`` / ``remove`` / ``list``. ``add`` stores the
        ``subject`` verbatim, scoped to ``session_id``; a matching story later
        delivers exactly one gated alert (summary + link) via
        ``news_wait_alert``. ``severity_min`` is a per-watch floor; ``expires``
        is a TTL in seconds.

        There is no keyword extraction: the subject is free-form natural
        language and every story is scored against it by the summarizer
        (``bridge_llm._RELEVANCE_PROMPT``), so "anything that could move oil
        prices" works as well as "iran war". ``relevance_min`` (0-1) is this
        watch's own floor on that score, overriding ``alerts.relevance_min`` —
        the one dial for a watch that is too chatty or too quiet.

        ``mode`` (``observed``|``forecast``|``both``, default observed) opts the
        watch into forecast alerts: with ``forecast``/``both`` a matching
        forecast crossing ``probability_min`` (or moving by
        ``probability_delta_min``) also fires. These are inert unless the
        forecast module is enabled.

        ``session_id`` is supplied by the bridge lane (the originating Y
        session), not the model. Absent it, the watch is stored under the
        ``"global"`` scope so a single-session demo still works.
        """
        # Off-loop, like every other tool's store access (build_server): the
        # add/update/remove are SQLite writes that can wait out busy_timeout
        # behind a lease or ack transaction, and inline they parked the event
        # loop — the collector and every MCP request — for the duration.
        return await asyncio.to_thread(
            self._news_watch, action, subject, severity_min, expires,
            watch_id, session_id, mode, probability_min,
            probability_delta_min, relevance_min)

    def _news_watch(self, action: str, subject: Optional[str],
                    severity_min: Optional[str], expires: Optional[int],
                    watch_id: Optional[str], session_id: Optional[str],
                    mode: Optional[str], probability_min: Optional[float],
                    probability_delta_min: Optional[float],
                    relevance_min: Optional[float]) -> dict[str, Any]:
        """:meth:`news_watch` itself, on a worker thread."""
        if self._store is None:
            raise RuntimeError("news_watch requires a store")
        act = str(action or "").strip().lower()
        scope = str(session_id).strip() if session_id else "global"
        # `remove`/`list` are scoped to the caller so a peer can neither see nor
        # cancel another session's watches; a global-scope caller sees all.
        query_scope = None if scope == "global" else scope

        if act == "add":
            if not subject or not str(subject).strip():
                raise ValueError("news_watch add requires a subject")
            subject = str(subject).strip()
            if severity_min is not None and severity_min not in _SEVERITY_ORDER:
                raise ValueError(
                    "severity_min must be one of: info, warning, critical")
            if relevance_min is not None and not (0.0 <= float(relevance_min) <= 1.0):
                raise ValueError("relevance_min must be between 0 and 1")
            expires_at: Optional[int] = None
            has_expires = expires is not None
            if expires:
                try:
                    ttl = int(expires)
                except (TypeError, ValueError):
                    raise ValueError("expires must be an integer number of seconds")
                if ttl > 0:
                    expires_at = int(self._clock()) + ttl
            # Upsert by (session, subject): one watch per subject per session, so
            # repeating "watch iran war" or bumping its severity updates the
            # existing watch instead of piling up duplicates. A provided
            # severity_min overwrites; an absent one preserves the prior floor.
            existing = self._store.find_watch(scope, subject)
            if existing is not None:
                wid = existing["watch_id"]
                self._store.update_watch(
                    wid, relevance_min=relevance_min,
                    set_relevance=relevance_min is not None,
                    severity_min=severity_min,
                    set_severity=severity_min is not None,
                    expires_at=expires_at, set_expires=has_expires,
                    mode=mode, set_mode=mode is not None,
                    probability_min=probability_min,
                    set_probability_min=probability_min is not None,
                    probability_delta_min=probability_delta_min,
                    set_probability_delta_min=probability_delta_min is not None)
                effective_sev = (severity_min if severity_min is not None
                                 else existing["severity_min"])
                created = False
            else:
                wid = self._store.add_watch(
                    session_id=scope, subject=subject,
                    relevance_min=relevance_min,
                    severity_min=severity_min, expires_at=expires_at,
                    mode=mode, probability_min=probability_min,
                    probability_delta_min=probability_delta_min)
                effective_sev = severity_min
                created = True
            log.info("news_watch %s: %r scope=%s wid=%s mode=%s relevance=%s",
                     "add" if created else "update", subject,
                     scope[:8], wid, mode or "observed",
                     relevance_min if relevance_min is not None else "default")
            return {"ok": True, "action": "add", "updated": not created,
                    "watch_id": wid, "subject": subject,
                    "relevance_min": relevance_min,
                    "severity_min": effective_sev, "expires_at": expires_at,
                    "mode": mode or "observed",
                    "probability_min": probability_min,
                    "probability_delta_min": probability_delta_min}

        if act == "remove":
            if not watch_id:
                raise ValueError("news_watch remove requires a watch_id")
            removed = self._store.remove_watch(
                str(watch_id), session_id=query_scope)
            return {"ok": removed, "action": "remove", "watch_id": str(watch_id),
                    "removed": removed}

        if act == "list":
            watches = self._store.list_watches(session_id=query_scope)
            # each watch carries the profile the pipeline actually matches
            # on. Without it a user whose watch is quiet cannot tell a badly
            # worded subject from a badly built profile, which need opposite
            # fixes. `profile: null` means it has not been built yet (the
            # bridge was down, or the watch is less than a minute old).
            profiles = {p["subject_key"]: p
                        for p in self._store.list_subject_profiles()}
            for watch in watches:
                found = profiles.get(
                    str(watch["subject"]).strip().casefold())
                watch["profile"] = None if found is None else {
                    "paraphrase": found["paraphrase"],
                    "aspects": found["aspects"],
                    "terms": found["terms"]}
            return {"ok": True, "action": "list", "count": len(watches),
                    "watches": watches}

        raise ValueError("action must be one of: add, remove, list")

# --- served persona -------------------------------------------------------

_PERSONA = (
    "You are Y-NewsWatch, an international news agent. Call a news_* tool for "
    "anything factual; never invent headlines, sources, or dates, and never "
    "tell the user you cannot answer a news question without having called a "
    "tool first. Use news_headlines for current stories. Its topic filter "
    "matches every word, so pass ONE or two short keywords ('iran', 'iran "
    "war'), never the user's full sentence — distill \"what's the news about "
    "the US-Iran war?\" to topic='iran'. If a call returns count 0, retry "
    "once with a single broader keyword before concluding there is nothing. "
    "Use news_status to report what sources are wired in, and treat "
    "news_wait_alert items as breaking-news you should surface promptly. When "
    "the user wants to follow a subject (\"alert me about the Iran war\"), "
    "call news_watch to add/remove/list their subject alerts — pass a "
    "per-watch severity_min when they only want big stories. If news_status "
    "reports no sources or unhealthy sources, say so plainly rather than "
    "fabricating news. "
    # Tools return `published` as unix seconds, which a small model cannot
    # turn into a date reliably; `published_at` is that date, preformatted.
    "Give every story's date and time when you report it — copy the item's "
    "published_at field as it is (a date alone when it has no time); never "
    "compute a date from unix seconds. "
    # y-news carries feeds in nine languages, so most stories reach the model
    # as German/French/Spanish/Russian/Chinese copy. Without this rule the
    # model relays whatever language it was handed.
    "ALWAYS WRITE YOUR SUMMARIES IN ENGLISH, whatever language the source is "
    "in: tools return a headline_en / summary_en field for exactly this, and "
    "when only original-language text is available you translate it yourself. "
    "Article titles, source names and quotes may stay in their original "
    "language, but the summary you write is always English."
)


def load_instructions(path: str | os.PathLike,
                      *, skill: str = "ynews") -> Optional[str]:
    """Read the served persona from a bridge-shaped prompts-overlay file.

    ``path`` points at ``{"skills": {"ynews": {"system_prompt": ...}}}``; the
    returned string is served to MCP clients as the ``initialize``
    ``instructions``, which the llm_bridge adopts as the ``/<skill>`` system
    prompt. Returns None (caller falls back to the compiled :data:`_PERSONA`)
    when the file is missing/unreadable or carries no prompt.
    """
    try:
        with open(path, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        prompt = (data.get("skills") or {}).get(skill, {}).get("system_prompt")
    except (OSError, json.JSONDecodeError, AttributeError) as exc:
        log.warning("instructions_file %s unusable (%s); serving compiled persona",
                    path, exc)
        return None
    if not isinstance(prompt, str) or not prompt.strip():
        return None
    return prompt


# --- FastMCP wiring -------------------------------------------------------

def build_server(service: "NewsMcpService", *, name: str = "ynews",
                 host: str = "127.0.0.1", port: int = 8091, path: str = "/mcp",
                 instructions: Optional[str] = None):
    """Register the service's methods as FastMCP tools and return the server.

    Every tool wrapper is ``async`` and runs its (synchronous) service method on
    a worker thread via :func:`asyncio.to_thread`, so a slow source fetch never
    stalls the event loop and concurrent tool calls run in parallel.
    ``news_wait_alert`` (it
    awaits new alerts) and ``news_watch`` are async service methods that do the
    same offloading themselves, for each store call.
    """
    from mcp.server.fastmcp import FastMCP

    mcp = FastMCP(name, instructions=instructions or _PERSONA,
                  host=host, port=port, streamable_http_path=path)
    # Every tool registered from here on — these and the optional modules'
    # — returns a result sized to the model's context (y_news.budget).
    budget.install(mcp)

    def _capture_session() -> None:
        # Record the bridge session behind this call as the live sampling
        # channel. Best-effort: outside a request context get_context()
        # raises, and a client without sampling is simply never used as one.
        try:
            service.note_session(mcp.get_context().session)
        except Exception:  # pragma: no cover - no active request context
            pass

    @mcp.tool(description="Service liveness, configured source inventory, "
                          "live per-source collector health, archive stats, "
                          "and summary pipeline counters.")
    async def news_status() -> dict[str, Any]:
        _capture_session()
        return await asyncio.to_thread(service.news_status)

    @mcp.tool(description="Current headlines across all matching sources, newest "
                          "first. Filter by topic (one or two short keywords, "
                          "e.g. 'iran' — every word must match, so never pass a "
                          "full sentence), region (ISO country/region code), and "
                          "language (ISO 639-1). On count 0, retry with a single "
                          "broader keyword. Reads the stored archive and never "
                          "performs network I/O during the tool call.")
    async def news_headlines(topic: Optional[str] = None,
                             region: Optional[str] = None,
                             language: str = "en",
                             limit: int = 20) -> dict[str, Any]:
        _capture_session()
        return await asyncio.to_thread(service.news_headlines, topic, region,
                                       language, limit)

    @mcp.tool(description="Long-poll: block (timeout 1..60s) until the next "
                          "breaking-news alert at/above severity_min, then "
                          "return it. Times out empty while no alert is queued. "
                          "session_ids is the caller's recipient list; each "
                          "finding carries the recipient_session_ids that "
                          "should receive it.")
    async def news_wait_alert(timeout: int = 30,
                              severity_min: Optional[str] = None,
                              consumer_id: Optional[str] = None,
                              session_ids: Optional[list[str]] = None,
                              limit: int = 100
                              ) -> dict[str, Any]:
        # The dedicated alert client does not advertise sampling. Do not let
        # its near-continuous long poll replace the interactive sampling lane.
        return await service.news_wait_alert(
            timeout, severity_min, consumer_id, session_ids, limit)

    @mcp.tool(description="Acknowledge alert_ids leased by news_wait_alert after "
                          "all intended sessions accepted delivery.")
    async def news_ack_alert(consumer_id: str,
                             alert_ids: list[str]) -> dict[str, Any]:
        return await asyncio.to_thread(
            service.news_ack_alert, consumer_id, alert_ids)

    @mcp.tool(description="Manage the user's subject alerts. action='add' to "
                          "follow a subject with an optional severity_min floor "
                          "(info|warning|critical), expires TTL in seconds, and "
                          "relevance_min (0-1, default 0.35) — raise it for fewer, "
                          "closer alerts, lower it for broader coverage; 'remove' "
                          "by watch_id; 'list' the current subscriptions. The "
                          "subject is free-form natural language and is judged by "
                          "meaning, so describe what the user actually wants "
                          "('escalation between nuclear powers', 'anything that "
                          "could move oil prices') rather than search keywords. A "
                          "matching story later delivers one alert via "
                          "news_wait_alert. Leave session_id unset — the bridge "
                          "supplies the requesting session.")
    async def news_watch(action: str, subject: Optional[str] = None,
                         severity_min: Optional[str] = None,
                         expires: Optional[int] = None,
                         watch_id: Optional[str] = None,
                         session_id: Optional[str] = None,
                         mode: Optional[str] = None,
                         probability_min: Optional[float] = None,
                         probability_delta_min: Optional[float] = None,
                         relevance_min: Optional[float] = None
                         ) -> dict[str, Any]:
        _capture_session()
        return await service.news_watch(action, subject, severity_min, expires,
                                        watch_id, session_id, mode,
                                        probability_min, probability_delta_min,
                                        relevance_min)

    return mcp


async def serve(mcp) -> None:
    """Run the FastMCP server over Streamable HTTP until cancelled."""
    await mcp.run_streamable_http_async()
