# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Forecast resolver — a sibling of the AlertMatcher.

The same deterministic matching over incoming ledger rows, the same gate
discipline (resolve once), running on the maintenance cadence. A
``resolution_rule`` is a stored predicate over *future* ledger rows; the
resolver evaluates it against events observed after the forecast was created and
up to ``min(now, horizon_end)`` — never leaking evidence from after the horizon.

:meth:`Resolver.resolve` returns a :class:`Resolution` (outcome + resolving
evidence + when) or ``None`` when the question is still open.
"""

from __future__ import annotations

import time
from dataclasses import dataclass
from typing import Any, Callable, Optional

from .. import pipeline


@dataclass
class Resolution:
    outcome: str
    evidence_ids: list[str]
    resolved_at: int


class Resolver:
    """Deterministic predicate evaluation over the event ledger."""

    def __init__(self, ledger: Any, *, clock: Callable[[], float] = time.time):
        self._ledger = ledger
        self._clock = clock

    def resolve(self, forecast: dict[str, Any], *,
                now: Optional[int] = None) -> Optional[Resolution]:
        now = int(now if now is not None else self._clock())
        rule = forecast.get("resolution_rule") or {}
        family = rule.get("family") or forecast.get("family")
        episode_id = rule.get("episode_id") or forecast.get("episode_id")
        created = int(rule.get("since", forecast.get("created_at") or 0))
        horizon = int(forecast.get("horizon_end") or 0)
        window_hi = min(now, horizon)

        events = [e for e in self._ledger.events_for_episode(
            str(episode_id), as_of=window_hi)
            if created < e["observed_at"] <= window_hi]

        handler = getattr(self, f"_resolve_{family}", None)
        hit = handler(forecast, rule, events, window_hi) if handler else None
        if hit is not None:
            return hit
        # No early "yes" yet. Once the horizon passes, an unmet question is a
        # "no" (families that need final-state evaluation handle it in-handler).
        if now >= horizon and family not in ("duration",):
            return Resolution(outcome="no", evidence_ids=[], resolved_at=horizon)
        if now >= horizon and family == "duration":
            return self._resolve_duration_final(rule, episode_id, horizon)
        return None

    # -- per-family predicates (early "yes") ------------------------------
    def _resolve_confirmation(self, forecast, rule, events, window_hi
                              ) -> Optional[Resolution]:
        need = int(rule.get("min_independent_source_groups", 3))
        for e in events:
            if self._ledger.event_source_groups(e["event_id"]) >= need:
                return Resolution("yes", [e["event_id"]], e["observed_at"])
        return None

    def _resolve_escalation(self, forecast, rule, events, window_hi
                            ) -> Optional[Resolution]:
        types = set(rule.get("event_types") or [])
        for e in events:
            if e["event_type"] in types:
                return Resolution("yes", [e["event_id"]], e["observed_at"])
        return None

    def _resolve_actor_action(self, forecast, rule, events, window_hi
                              ) -> Optional[Resolution]:
        types = set(rule.get("event_types") or [])
        actor_toks = pipeline.tokenize(rule.get("actor"))
        for e in events:
            if types and e["event_type"] not in types:
                continue
            if actor_toks and not (actor_toks & pipeline.tokenize(e["actor"])):
                continue
            return Resolution("yes", [e["event_id"]], e["observed_at"])
        return None

    def _resolve_new_actor(self, forecast, rule, events, window_hi
                           ) -> Optional[Resolution]:
        baseline = set(rule.get("baseline_actors") or [])
        for e in events:
            toks = pipeline.tokenize(e["actor"])
            if toks and not (toks <= baseline):
                return Resolution("yes", [e["event_id"]], e["observed_at"])
        return None

    def _resolve_volume(self, forecast, rule, events, window_hi
                        ) -> Optional[Resolution]:
        threshold = int(rule.get("threshold", 0))
        if threshold <= 0:
            return None
        ordered = sorted(events, key=lambda e: e["observed_at"])
        if len(ordered) >= threshold:
            hit = ordered[threshold - 1]
            return Resolution("yes", [e["event_id"] for e in ordered[:threshold]],
                              hit["observed_at"])
        return None

    def _resolve_duration(self, forecast, rule, events, window_hi
                          ) -> Optional[Resolution]:
        # Duration only settles at the horizon (see resolve()).
        return None

    def _resolve_duration_final(self, rule, episode_id, horizon
                                ) -> Resolution:
        window = int(rule.get("active_window_secs", 3 * 86400))
        lo = horizon - window
        events = self._ledger.events_for_episode(str(episode_id), as_of=horizon)
        active_events = [e for e in events if lo <= e["observed_at"] <= horizon]
        if active_events:
            return Resolution("yes", [e["event_id"] for e in active_events[:3]],
                              horizon)
        # No events in the window — fall back to member-story activity.
        for sid in self._ledger.episode_story_ids(str(episode_id)):
            story = self._ledger._store.get_story(sid)
            if story and story["last_ts"] and lo <= story["last_ts"] <= horizon:
                return Resolution("yes", [], horizon)
        return Resolution("no", [], horizon)


__all__ = ["Resolution", "Resolver"]
