# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Ledger ingest — the ``on_summary`` hook.

Registered on the dispatcher's ``on_summaries`` fan-out beside the
:class:`~y_news.alerts.AlertMatcher`, so every recorded summary reaches the
ledger without rewriting the dispatcher (the fan-out seam). Each summary:

1. **always** opens or extends the story's **episode** (entity-overlap
   clustering over stories — no LLM, so the graph is never empty even when
   sampling is down);
2. when the summary carried a validated ``events`` array (the augmented
   summary call), deterministically validates each candidate against the
   story's entity set + window, dedupes against the episode's recent events,
   and persists surviving ``event`` rows plus ``event_evidence`` linking each to
   the story's articles (with their publisher ``source_group`` for later
   independent-corroboration accounting).

A failure here never breaks summarizing — the dispatcher wraps every hook.
"""

from __future__ import annotations

import logging
import time
from typing import Any, Callable, Optional

from ..sources import source_group_of
from .extract import validate_events
from .ledger import Ledger

log = logging.getLogger("y_news.events.ingest")

_DEDUPE_WINDOW_SECS = 2 * 86400


class LedgerIngest:
    """The ``on_summary`` callback populating the event/episode ledger."""

    def __init__(self, ledger: Ledger, *, cfg: dict[str, Any],
                 source_catalog: Optional[dict[str, Any]] = None,
                 clock: Callable[[], float] = time.time):
        self._ledger = ledger
        self._store = ledger._store
        self._cfg = dict(cfg or {})
        self._catalog = dict(source_catalog or {})
        self._clock = clock
        self._window_days = int(self._cfg.get("episode_window_days", 30))
        self._max_events = int(self._cfg.get("max_events_per_summary", 2))

    async def on_summary(self, summary: dict[str, Any]) -> Optional[str]:
        """Ingest one recorded summary; return the episode id (for tests)."""
        story_id = str(summary.get("story_id") or "")
        if not story_id:
            return None
        now = int(self._clock())
        entities = summary.get("entities")
        first_seen = summary.get("first_seen")

        episode_id = self._ledger.assign_episode(
            story_id=story_id, entities=entities,
            first_ts=first_seen, last_ts=now,
            window_days=self._window_days, now=now)

        raw = summary.get("events")
        if raw:
            self._ingest_events(story_id, episode_id, entities, first_seen,
                                now, raw)
        return episode_id

    def _ingest_events(self, story_id: str, episode_id: str, entities: Any,
                       first_seen: Any, now: int, raw: Any) -> None:
        candidates = validate_events(
            raw, entities=entities, first_seen=first_seen, observed_at=now,
            max_events=self._max_events)
        if not candidates:
            return
        existing = self._ledger.existing_event_keys(
            episode_id, since=now - _DEDUPE_WINDOW_SECS)
        articles = self._store.articles_for_story(story_id)
        inserted = 0
        for cand in candidates:
            key = cand.dedupe_key(episode_id, now)
            if key in existing:
                continue
            existing.add(key)
            event_id = self._ledger.insert_event(
                cand, story_id=story_id, episode_id=episode_id,
                observed_at=now)
            self._attach_evidence(event_id, articles)
            inserted += 1
        if inserted:
            self._ledger.refresh_episode(
                episode_id, now=now, window_days=self._window_days)
            log.debug("ledger: +%d event(s) on episode %s (story %s)",
                      inserted, episode_id, story_id)

    def _attach_evidence(self, event_id: str, articles: list[Any]) -> None:
        """Link an event to its story's articles (evidence n:m), tagging each
        with its publisher group so corroboration counts independent sources."""
        for art in articles:
            aid = art["id"]
            src = art["source"]
            group = source_group_of(str(src or ""), self._catalog)
            self._ledger.add_evidence(
                event_id, aid, source_group=group, stance="reports")


__all__ = ["LedgerIngest"]
