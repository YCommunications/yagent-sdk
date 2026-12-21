# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Template question generation.

Questions come from **templates over the ledger**, never free text — only the
six families whose ``resolution_rule`` the :mod:`~y_news.forecast.resolver` can
settle automatically from arriving events/state. Each template inspects an
active episode and emits a fully-operationalized :class:`QuestionSpec` (closed
outcome set + horizon + stored predicate). Generation is idempotent: a
``dedupe_key`` of ``(episode, family, subject)`` means one live question per
subject, enforced by a UNIQUE index in the registry.
"""

from __future__ import annotations

import time
from dataclasses import dataclass, field
from typing import Any, Callable, Optional

from .. import pipeline

# Per-family default horizons (seconds) and the event classes that satisfy them.
_HORIZONS = {
    "confirmation": 6 * 3600,
    "escalation": 7 * 86400,
    "actor_action": 7 * 86400,
    "new_actor": 7 * 86400,
    "volume": 7 * 86400,
    "duration": 7 * 86400,
}
_ESCALATION_TYPES = ["CONFLICT.STRIKE", "CONFLICT.CASUALTIES"]
_DURATION_ACTIVE_WINDOW = 3 * 86400
_VOLUME_MULTIPLIER = 1.5   # "exceeds" = > 1.5× the trailing baseline


@dataclass
class QuestionSpec:
    """A fully-operationalized template question ready to register."""

    family: str
    question: str
    resolution_rule: dict[str, Any]
    horizon_end: int
    episode_id: str
    dedupe_key: str
    outcomes: list[str] = field(default_factory=lambda: ["yes", "no"])


class TemplateGenerator:
    """Emit auto-resolvable questions for active episodes."""

    def __init__(self, ledger: Any, *, families: Optional[list[str]] = None,
                 clock: Callable[[], float] = time.time):
        self._ledger = ledger
        self._families = list(families or _HORIZONS.keys())
        self._clock = clock

    def generate(self, *, now: Optional[int] = None,
                 window_days: int = 30) -> list[QuestionSpec]:
        now = int(now if now is not None else self._clock())
        since = now - window_days * 86400
        specs: list[QuestionSpec] = []
        for ep in self._ledger.recent_episodes(since=since, status="active",
                                                limit=100):
            specs.extend(self._for_episode(ep, now))
        return specs

    def _for_episode(self, ep: dict[str, Any], now: int) -> list[QuestionSpec]:
        episode_id = ep["episode_id"]
        title = ep["title"] or episode_id
        state = self._ledger.latest_episode_state(episode_id, as_of=now) or {}
        events = self._ledger.events_for_episode(episode_id, as_of=now)
        out: list[QuestionSpec] = []

        def add(spec: Optional[QuestionSpec]) -> None:
            if spec is not None:
                out.append(spec)

        if "confirmation" in self._families:
            add(self._confirmation(episode_id, title, now, state))
        if "escalation" in self._families:
            add(self._escalation(episode_id, title, now, state))
        if "actor_action" in self._families:
            add(self._actor_action(episode_id, title, now, ep, events))
        if "new_actor" in self._families:
            add(self._new_actor(episode_id, title, now, ep, events))
        if "volume" in self._families:
            add(self._volume(episode_id, title, now, events))
        if "duration" in self._families:
            add(self._duration(episode_id, title, now))
        # Stamp the episode's stage at creation onto every rule so the
        # transition forecaster can condition on it later (empirical table).
        stage = state.get("stage")
        if stage:
            for spec in out:
                spec.resolution_rule.setdefault("stage", stage)
        return out

    # -- families ---------------------------------------------------------
    def _confirmation(self, episode_id, title, now, state) -> Optional[QuestionSpec]:
        # Only worth asking while corroboration is still thin.
        corr = int(state.get("independent_corroboration") or 0)
        if corr >= 3:
            return None
        horizon = now + _HORIZONS["confirmation"]
        return QuestionSpec(
            family="confirmation",
            question=f"Will developments in \"{title}\" be independently "
                     f"confirmed by ≥ 3 source groups within 6 hours?",
            resolution_rule={"family": "confirmation", "episode_id": episode_id,
                             "min_independent_source_groups": 3, "since": now},
            horizon_end=horizon, episode_id=episode_id,
            dedupe_key=f"{episode_id}:confirmation")

    def _escalation(self, episode_id, title, now, state) -> Optional[QuestionSpec]:
        stage = state.get("stage")
        if stage in ("peaking", "declining"):
            return None  # already escalated / cooling — not a live question
        horizon = now + _HORIZONS["escalation"]
        return QuestionSpec(
            family="escalation",
            question=f"Will \"{title}\" escalate to a strike/casualty event "
                     f"within 7 days?",
            resolution_rule={"family": "escalation", "episode_id": episode_id,
                             "event_types": _ESCALATION_TYPES, "since": now},
            horizon_end=horizon, episode_id=episode_id,
            dedupe_key=f"{episode_id}:escalation")

    def _actor_action(self, episode_id, title, now, ep, events) -> Optional[QuestionSpec]:
        # Ask about the episode's leading actor performing a conflict action.
        actors = [ent for ent in ep.get("top_entities") or []]
        if not actors:
            return None
        actor = actors[0]
        horizon = now + _HORIZONS["actor_action"]
        return QuestionSpec(
            family="actor_action",
            question=f"Will {actor} carry out a conflict action in \"{title}\" "
                     f"within 7 days?",
            resolution_rule={"family": "actor_action", "episode_id": episode_id,
                             "actor": actor,
                             "event_types": ["CONFLICT.STRIKE",
                                             "CONFLICT.CLASH",
                                             "CONFLICT.ADVANCE",
                                             "CONFLICT.CASUALTIES"],
                             "since": now},
            horizon_end=horizon, episode_id=episode_id,
            dedupe_key=f"{episode_id}:actor_action:{actor.casefold()}")

    def _new_actor(self, episode_id, title, now, ep, events) -> Optional[QuestionSpec]:
        baseline = sorted({tok for e in events
                           for tok in pipeline.tokenize(e["actor"])}
                          | {tok for ent in ep.get("top_entities") or []
                             for tok in pipeline.tokenize(ent)})
        if not baseline:
            return None
        horizon = now + _HORIZONS["new_actor"]
        return QuestionSpec(
            family="new_actor",
            question=f"Will a new actor enter \"{title}\" within 7 days?",
            resolution_rule={"family": "new_actor", "episode_id": episode_id,
                             "baseline_actors": baseline, "since": now},
            horizon_end=horizon, episode_id=episode_id,
            dedupe_key=f"{episode_id}:new_actor")

    def _volume(self, episode_id, title, now, events) -> Optional[QuestionSpec]:
        # Baseline = events in the trailing week; ask whether the next week
        # exceeds 1.5× that. Skip cold episodes (no baseline to beat).
        week = now - 7 * 86400
        baseline = sum(1 for e in events if e["observed_at"] >= week)
        if baseline < 1:
            return None
        threshold = int(baseline * _VOLUME_MULTIPLIER) + 1
        horizon = now + _HORIZONS["volume"]
        return QuestionSpec(
            family="volume",
            question=f"Will \"{title}\" produce more than {threshold} events "
                     f"in the next 7 days (baseline {baseline})?",
            resolution_rule={"family": "volume", "episode_id": episode_id,
                             "threshold": threshold, "since": now},
            horizon_end=horizon, episode_id=episode_id,
            dedupe_key=f"{episode_id}:volume")

    def _duration(self, episode_id, title, now) -> Optional[QuestionSpec]:
        horizon = now + _HORIZONS["duration"]
        return QuestionSpec(
            family="duration",
            question=f"Will \"{title}\" still be active after 7 days?",
            resolution_rule={"family": "duration", "episode_id": episode_id,
                             "active_window_secs": _DURATION_ACTIVE_WINDOW,
                             "since": now},
            horizon_end=horizon, episode_id=episode_id,
            dedupe_key=f"{episode_id}:duration")


__all__ = ["QuestionSpec", "TemplateGenerator"]
